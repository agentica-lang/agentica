/*
 * Diagnostics in the plain, --ai and --json formats (the same as
 * compiler/diagnostics/diagnostic_*.agc), the unobserved-crash summary, and the stack trace of a
 * runtime error (agc_stack_capture and its printers). Core layer. Design:
 * docs/vm/02-reference-behavior.md §2.5.
 */
#include "core.h"

#include <inttypes.h>
#include <string.h>

static const char in_task[] = " in a task";
/* The words of the block and lambda names (agc_block_word). */
static const char *const block_words[] = {"block", "lambda"};
static const char cut_mark[] = "...";
static const size_t stack_name_max = 256;
/* The most prelude or native frames agc_error_location passes over before it gives up with an empty location: an
   error is built on every failed call, and the walk charges no steps, so its cost must not grow with the stack. A
   prelude function nests a few frames deep at most, so 16 is never reached by the user's call. */
static const uint32_t location_skips = 16;

typedef struct {
  const char *text;
  size_t start, end, chars;
} source_line;

typedef struct {
  const char *text;
  size_t len;
} name_view;

/* skips: how many frames take_frame may pass over (prelude, native) before it stops with no frame. past_extern: pass
   over the frame of an extern function too while its Native.call runs (in_native_call). */
typedef struct {
  const agc_program *program;
  uint32_t error_span, skips;
  bool past_extern;
} frame_walk;

/* Where a walk of the frames is: below frame `at` of `frames`, then in the segments below (agc_frame_segment, the outer
   frames of the callbacks of native code that run now). */
typedef struct {
  const agc_frame *frames;
  uint32_t at;
  const agc_frame_segment *below;
} frame_cursor;

static source_line line_of(const agc_source *source, uint32_t line) {
  source_line l;
  l.text = source->text->data;
  l.start = source->line_start[line - 1];
  l.end = line < source->lines ? source->line_start[line] - 1 : source->text->bytes;
  l.chars = source->line_chars[line - 1];
  if (l.end > l.start && l.text[l.end - 1] == '\r') {
    l.end--;
    l.chars--;
  }
  return l;
}

static void put_text(FILE *err, const char *text, size_t len) {
  if (len) fwrite(text, 1, len, err);
}

static void put_json_body(FILE *err, const char *text, size_t len) {
  for (size_t i = 0; i < len; i++) {
    uint8_t c = (uint8_t)text[i];
    switch (c) {
      case '"': fputs("\\\"", err); break;
      case '\\': fputs("\\\\", err); break;
      case '\b': fputs("\\b", err); break;
      case '\f': fputs("\\f", err); break;
      case '\n': fputs("\\n", err); break;
      case '\r': fputs("\\r", err); break;
      case '\t': fputs("\\t", err); break;
      default:
        if (c < 0x20 || c == 0x7F)
          fprintf(err, "\\u%04x", (unsigned)c);
        else
          fputc(c, err);
    }
  }
}

static void put_json(FILE *err, const char *text, size_t len) {
  fputc('"', err);
  put_json_body(err, text, len);
  fputc('"', err);
}

static size_t breaks(const char *text, size_t len) {
  size_t n = 0;
  for (size_t i = 0; i < len; i++) n += text[i] == '\n' || text[i] == '\r';
  return n;
}

static char *put_line(char *put, const char *text, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (text[i] == '\n' || text[i] == '\r') {
      *put++ = '\\';
      *put++ = text[i] == '\n' ? 'n' : 'r';
    } else {
      *put++ = text[i];
    }
  }
  return put;
}

static void put_flat(FILE *err, const char *text, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (text[i] == '\n' || text[i] == '\r')
      fputs(text[i] == '\n' ? "\\n" : "\\r", err);
    else
      fputc(text[i], err);
  }
}

/* A stack line prints names from the program file, so each one is cut to
 * stack_name_max bytes, at a character boundary, and ends with cut_mark. */
static size_t capped_len(const char *text, size_t len) {
  if (len <= stack_name_max) return len;
  size_t cut = stack_name_max;
  while (cut > 0 && ((uint8_t)text[cut] & 0xC0) == 0x80) cut--;
  return cut;
}

static void put_capped_flat(FILE *err, const char *text, size_t len) {
  size_t cut = capped_len(text, len);
  put_flat(err, text, cut);
  if (cut < len) fputs(cut_mark, err);
}

static void put_capped_json(FILE *err, const char *text, size_t len) {
  size_t cut = capped_len(text, len);
  fputc('"', err);
  put_json_body(err, text, cut);
  if (cut < len) fputs(cut_mark, err);
  fputc('"', err);
}

static name_view display_name(const agc_string *name) {
  name_view view = {name->data, name->bytes};
  if (view.len > 1 && view.text[0] == '@') {
    size_t digits = 1;
    while (digits < view.len && view.text[digits] >= '0' && view.text[digits] <= '9') digits++;
    if (digits > 1 && digits + 2 < view.len && view.text[digits] == ':' && view.text[digits + 1] == ':') {
      view.text += digits + 2;
      view.len -= digits + 2;
    }
  }
  size_t word = agc_block_word(view.text, view.len);
  if (word) view.len = word;
  return view;
}

size_t agc_block_word(const char *name, size_t len) {
  for (size_t i = 0; i < sizeof block_words / sizeof block_words[0]; i++) {
    size_t word = strlen(block_words[i]);
    if (len > word && memcmp(name, block_words[i], word) == 0 && name[word] == '@') return word;
  }
  return 0;
}

static uint32_t call_span(const agc_function *f, uint32_t pc) {
  if (f->count == 0) return f->span;
  uint32_t at = pc ? pc - 1 : 0;
  return f->spans[at < f->count ? at : f->count - 1];
}

static bool same_place(const agc_program *p, uint32_t a, uint32_t b) {
  if (a == b) return true;
  const agc_span *x = &p->spans[a], *y = &p->spans[b];
  return x->source == y->source && x->start_line == y->start_line && x->start_column == y->start_column;
}

/* Whether FRAME is at the call of the Native.call builtin: the frame of a function of an extern block, whose body the
   lowering writes (compiler/lower/lower_native.agc) with the span of the declaration on every instruction. The place
   the user knows is the call of that function, in the frame below. */
static bool in_native_call(const agc_program *p, const agc_frame *frame) {
  const agc_function *f = &p->functions[frame->function];
  if (frame->pc == 0 || frame->pc > f->count) return false;
  agc_instr in = f->code[frame->pc - 1];
  uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
  if (in.op != AGC_OP_CALL_BUILTIN || bx >= p->builtin_count) return false;
  const char *name = p->builtins[bx]->name;
  return strcmp(name, AGC_NATIVE_CALL) == 0 || strcmp(name, AGC_NATIVE_CALL_MAIN) == 0;
}

static bool take_frame(const frame_walk *w, frame_cursor *cursor, bool innermost, agc_stack_line *line) {
  const agc_program *p = w->program;
  for (uint32_t skipped = 0;; skipped++) {
    if (skipped > w->skips) return false;
    if (cursor->at == 0) {
      if (!cursor->below) return false;
      *cursor = (frame_cursor){cursor->below->frames, cursor->below->count, cursor->below->below};
      continue;
    }
    const agc_frame *frame = &cursor->frames[--cursor->at];
    /* A prelude frame is skipped like a native one: the user's code called it, and an error in it is reported at the
       user's call (agc_fail), so the line of the user's frame is the place to look at. */
    if (frame->native || frame->function >= p->function_count || p->functions[frame->function].prelude) continue;
    if (w->past_extern && in_native_call(p, frame)) continue;
    uint32_t span = innermost ? w->error_span : call_span(&p->functions[frame->function], frame->pc);
    line->function = frame->function;
    line->span = span < p->span_count ? span : 0;
    line->repeat = 1;
    line->tail = frame->tail;
    return true;
  }
}

static bool take_entry(const frame_walk *w, frame_cursor *cursor, bool innermost, agc_stack_line *line) {
  if (!take_frame(w, cursor, innermost, line)) return false;
  for (;;) {
    frame_cursor mark = *cursor;
    agc_stack_line more;
    if (!take_frame(w, cursor, false, &more)) return true;
    if (more.function != line->function || more.tail != line->tail || !same_place(w->program, more.span, line->span)) {
      *cursor = mark;
      return true;
    }
    line->repeat++;
  }
}

void agc_stack_capture(const agc_vm *vm, agc_outcome *outcome) {
  agc_stack *stack = &outcome->stack;
  const agc_task *t = vm->task;
  stack->shown = false;
  if (!vm->in_turn || !t || !t->frames || t->frame_count > t->frame_capacity) return;
  const agc_program *p = vm->rt->program;
  frame_walk w = {p, outcome->span < p->span_count ? outcome->span : 0, UINT32_MAX, false};
  agc_stack_line line;
  uint32_t entries = 0;
  frame_cursor cursor = {t->frames, t->frame_count, t->below};
  uint64_t frames = 0;
  while (take_entry(&w, &cursor, entries == 0, &line)) {
    entries++;
    frames += line.repeat;
  }
  if (entries == 0 || (frames < 2 && t == vm->rt->main)) return;
  bool cut = entries > AGC_STACK_HEAD + AGC_STACK_TAIL;
  stack->count = 0;
  stack->omitted = 0;
  cursor = (frame_cursor){t->frames, t->frame_count, t->below};
  for (uint32_t index = 0; take_entry(&w, &cursor, index == 0, &line); index++) {
    if (!cut || index < AGC_STACK_HEAD || index >= entries - AGC_STACK_TAIL)
      stack->lines[stack->count++] = line;
    else
      stack->omitted += line.repeat;
  }
  stack->head = cut ? AGC_STACK_HEAD : stack->count;
  stack->spawned = t->spawned && t->spawn_span < p->span_count;
  stack->spawn_span = t->spawn_span;
  stack->shown = true;
}

/* Writes N in decimal at the end of the buffer that ends at END, and returns where it starts. */
static char *put_decimal(char *end, uint32_t n) {
  do {
    *--end = (char)('0' + n % 10);
    n /= 10;
  } while (n);
  return end;
}

agc_string *agc_error_location(const agc_vm *vm) {
  const agc_task *t = vm->task;
  if (!vm->in_turn || !t || !t->frames || t->frame_count > t->frame_capacity) return vm->rt->empty_string;
  const agc_program *p = vm->rt->program;
  frame_walk w = {p, 0, location_skips, true};
  frame_cursor cursor = {t->frames, t->frame_count, t->below};
  agc_stack_line line;
  /* Not innermost: that span is the failing instruction's, which agc_fail is given; here the frame's pc is the call
     of the builtin that builds the error, as the stack trace of a halt in that builtin shows it. */
  if (!take_frame(&w, &cursor, false, &line) || line.span >= p->span_count) return vm->rt->empty_string;
  const agc_span *span = &p->spans[line.span];
  if (span->source >= p->source_count) return vm->rt->empty_string;
  const agc_source *source = &p->sources[span->source];
  const agc_string *file = source->stored ? source->stored : source->name;
  /* ":line:col" by hand, from the end: snprintf was most of the cost of building an error. */
  char numbers[24];
  char *end = numbers + sizeof numbers;
  char *at = put_decimal(end, span->start_column);
  *--at = ':';
  at = put_decimal(at, span->start_line);
  *--at = ':';
  size_t tail = (size_t)(end - at);
  agc_string *text = agc_new_string(agc_size_add(file->bytes, tail), agc_size_add(file->chars, tail));
  memcpy(text->data, file->data, file->bytes);
  memcpy(text->data + file->bytes, at, tail);
  return text;
}

static void put_place(FILE *err, const agc_program *p, uint32_t index) {
  const agc_span *span = &p->spans[index];
  const agc_string *file = p->sources[span->source].name;
  put_capped_flat(err, file->data, file->bytes);
  fprintf(err, ":%u:%u", (unsigned)span->start_line, (unsigned)span->start_column);
}

static void put_stack_text(FILE *err, const agc_program *p, const agc_stack *stack) {
  for (uint32_t i = 0; i < stack->count; i++) {
    const agc_stack_line *line = &stack->lines[i];
    if (i == stack->head && stack->omitted)
      fprintf(err, "    ... %" PRIu64 " frame%s not shown ...\n", stack->omitted, stack->omitted == 1 ? "" : "s");
    name_view name = display_name(p->functions[line->function].name);
    fputs("    ", err);
    put_capped_flat(err, name.text, name.len);
    fputs(" at ", err);
    put_place(err, p, line->span);
    if (line->repeat > 1) fprintf(err, " (%u times)", (unsigned)line->repeat);
    if (line->tail) fputs(" (after a tail call)", err);
    fputc('\n', err);
  }
  if (stack->spawned) {
    fputs("    task spawned at ", err);
    put_place(err, p, stack->spawn_span);
    fputc('\n', err);
  }
}

static agc_string *capped_string(const char *text, size_t len) {
  size_t cut = capped_len(text, len);
  size_t total = cut < len ? agc_size_add(cut, sizeof cut_mark - 1) : cut;
  char *buffer = agc_alloc_atomic(total);
  memcpy(buffer, text, cut);
  if (cut < len) memcpy(buffer + cut, cut_mark, sizeof cut_mark - 1);
  return agc_utf8_decode((const uint8_t *)buffer, total, "\xEF\xBF\xBD");
}

static agc_value json_text(const char *text, size_t len) {
  return agc_json_leaf(AGC_JSON_STRING, agc_string_value(capped_string(text, len)));
}

static agc_value place_value(const agc_program *p, uint32_t index, const agc_string *function, uint32_t repeat,
                             bool tail) {
  const agc_span *span = &p->spans[index];
  const agc_string *file = p->sources[span->source].name;
  agc_json_member *m = agc_alloc(agc_size_mul(6, sizeof(agc_json_member)));
  size_t n = 0;
  m[n++] = agc_json_pair("column", agc_json_number(span->start_column));
  m[n++] = agc_json_pair("file", json_text(file->data, file->bytes));
  if (function) {
    name_view name = display_name(function);
    m[n++] = agc_json_pair("function", json_text(name.text, name.len));
  }
  m[n++] = agc_json_pair("line", agc_json_number(span->start_line));
  if (repeat > 1) m[n++] = agc_json_pair("repeat", agc_json_number(repeat));
  if (tail) m[n++] = agc_json_pair("tail", agc_json_leaf(AGC_JSON_BOOL, agc_bool(true)));
  return agc_json_object(m, n);
}

static agc_value json_position(uint32_t line, uint32_t column) {
  agc_json_member *m = agc_alloc(2 * sizeof(agc_json_member));
  m[0] = agc_json_pair("column", agc_json_number(column));
  m[1] = agc_json_pair("line", agc_json_number(line));
  return agc_json_object(m, 2);
}

agc_string *agc_json_line(agc_vm *vm, agc_json_member *members, size_t n) {
  agc_string *line = agc_json_encode(vm, agc_json_object(members, n), 0);
  return agc_concat(line, agc_make_string("\n", 1, 1));
}

agc_value agc_span_range(const agc_span *span) {
  agc_json_member *m = agc_alloc(2 * sizeof(agc_json_member));
  m[0] = agc_json_pair("end", json_position(span->end_line, span->end_column));
  m[1] = agc_json_pair("start", json_position(span->start_line, span->start_column));
  return agc_json_object(m, 2);
}

size_t agc_stack_members(const agc_program *p, const agc_stack *stack, agc_json_member out[3]) {
  size_t n = 0;
  if (stack->spawned) out[n++] = agc_json_pair("spawned_at", place_value(p, stack->spawn_span, NULL, 0, false));
  agc_value *items = agc_alloc(agc_size_mul(stack->count ? stack->count : 1, sizeof(agc_value)));
  for (uint32_t i = 0; i < stack->count; i++) {
    const agc_stack_line *line = &stack->lines[i];
    items[i] = place_value(p, line->span, p->functions[line->function].name, line->repeat, line->tail);
  }
  out[n++] = agc_json_pair("stack", agc_json_array(agc_list_from_array(items, stack->count)));
  if (stack->omitted) out[n++] = agc_json_pair("stack_omitted", agc_json_number(stack->omitted));
  return n;
}

static void put_json_place(FILE *err, const agc_program *p, uint32_t index, const agc_string *function) {
  const agc_span *span = &p->spans[index];
  const agc_string *file = p->sources[span->source].name;
  fprintf(err, "{\"column\":%u,\"file\":", (unsigned)span->start_column);
  put_capped_json(err, file->data, file->bytes);
  if (function) {
    name_view name = display_name(function);
    fputs(",\"function\":", err);
    put_capped_json(err, name.text, name.len);
  }
  fprintf(err, ",\"line\":%u", (unsigned)span->start_line);
}

static void put_json_stack(FILE *err, const agc_program *p, const agc_stack *stack) {
  if (stack->spawned) {
    fputs(",\"spawned_at\":", err);
    put_json_place(err, p, stack->spawn_span, NULL);
    fputc('}', err);
  }
  fputs(",\"stack\":[", err);
  for (uint32_t i = 0; i < stack->count; i++) {
    const agc_stack_line *line = &stack->lines[i];
    if (i) fputc(',', err);
    put_json_place(err, p, line->span, p->functions[line->function].name);
    if (line->repeat > 1) fprintf(err, ",\"repeat\":%u", (unsigned)line->repeat);
    if (line->tail) fputs(",\"tail\":true", err);
    fputc('}', err);
  }
  fputc(']', err);
  if (stack->omitted) fprintf(err, ",\"stack_omitted\":%" PRIu64, stack->omitted);
}

static bool trimmed(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

static void print_json(FILE *err, const agc_program *p, const agc_outcome *outcome, bool task) {
  const agc_span *span = &p->spans[outcome->span];
  const agc_string *name = p->sources[span->source].name;
  fputs("{\"code\":", err);
  put_json(err, outcome->code, strlen(outcome->code));
  fputs(",\"file\":", err);
  put_json(err, name->data, name->bytes);
  fputs(",\"message\":", err);
  put_json(err, outcome->message, outcome->message_len);
  fprintf(err, ",\"range\":{\"end\":{\"column\":%u,\"line\":%u},\"start\":{\"column\":%u,\"line\":%u}}",
          (unsigned)span->end_column, (unsigned)span->end_line, (unsigned)span->start_column,
          (unsigned)span->start_line);
  if (outcome->stack.shown) put_json_stack(err, p, &outcome->stack);
  fputs(task ? ",\"task\":true}\n" : "}\n", err);
}

static void print_ai(FILE *err, const agc_program *p, const agc_outcome *outcome, bool task) {
  const agc_span *span = &p->spans[outcome->span];
  const agc_source *source = &p->sources[span->source];
  source_line l = line_of(source, span->start_line);
  while (l.start < l.end && trimmed(l.text[l.start])) l.start++;
  while (l.end > l.start && trimmed(l.text[l.end - 1])) l.end--;
  if (!task) fputs("check failed: 1 error\n\n", err);
  fprintf(err, "[%s]%s\n  message: ", outcome->code, task ? in_task : "");
  put_text(err, outcome->message, outcome->message_len);
  fputs("\n  at: ", err);
  put_text(err, source->name->data, source->name->bytes);
  fprintf(err, ":%u:%u\n  source: ", (unsigned)span->start_line, (unsigned)span->start_column);
  put_text(err, l.text + l.start, l.end - l.start);
  fputc('\n', err);
  if (outcome->stack.shown) {
    fputs("  stack:\n", err);
    put_stack_text(err, p, &outcome->stack);
  }
}

static void put_stack_after(FILE *err, const agc_program *p, const agc_outcome *outcome) {
  if (!outcome->stack.shown) return;
  fputs("  = stack, innermost first:\n", err);
  put_stack_text(err, p, &outcome->stack);
}

static void print_plain(FILE *err, const agc_program *p, const agc_outcome *outcome, bool task) {
  const agc_span *span = &p->spans[outcome->span];
  const agc_source *source = &p->sources[span->source];
  uint32_t line = span->start_line;
  uint32_t column = span->start_column;
  source_line l = line_of(source, line);
  size_t room = l.chars > column - 1 ? l.chars - (column - 1) : 1;
  size_t wanted = span->end_line == line ? span->end_column - column : room;
  size_t width = wanted < room ? wanted : room;
  if (width < 1) width = 1;
  int gutter = snprintf(NULL, 0, "%u", (unsigned)line);

  put_text(err, source->name->data, source->name->bytes);
  fprintf(err, ":%u:%u error[%s]%s\n", (unsigned)line, (unsigned)column, outcome->code, task ? in_task : "");
  put_text(err, outcome->message, outcome->message_len);
  size_t shown = l.start;
  while (shown < l.end && trimmed(l.text[shown])) shown++;
  if (shown == l.end) {
    /* Nothing to mark: every line of a program built with --no-source is blank, and so may be the first line of any
       file, where an error of the run as a whole (a deadlock) points. */
    fputc('\n', err);
    put_stack_after(err, p, outcome);
    return;
  }
  fprintf(err, "\n\n%u | ", (unsigned)line);
  put_text(err, l.text + l.start, l.end - l.start);
  fprintf(err, "\n%*s | ", gutter, "");
  size_t at = l.start;
  for (size_t i = 0; i < column - 1; i++) {
    if (at < l.end) {
      fputc(l.text[at] == '\t' ? '\t' : ' ', err);
      at += agc_utf8_width((uint8_t)l.text[at]);
    } else {
      fputc(' ', err);
    }
  }
  for (size_t i = 0; i < width; i++) fputc('^', err);
  fputc('\n', err);
  put_stack_after(err, p, outcome);
}

void agc_print_diagnostic(FILE *err, const agc_program *p, const agc_outcome *outcome, agc_style style, bool task) {
  if (style == AGC_STYLE_JSON)
    print_json(err, p, outcome, task);
  else if (style == AGC_STYLE_AI)
    print_ai(err, p, outcome, task);
  else
    print_plain(err, p, outcome, task);
  fflush(err);
}

/* One line: line breaks in the path or the message are written as \n, \r. */
agc_string *agc_crash_text(const agc_program *p, const agc_outcome *outcome) {
  const agc_span *span = &p->spans[outcome->span];
  const agc_string *name = p->sources[span->source].name;
  char at[48];
  int n = snprintf(at, sizeof at, ":%u:%u: ", (unsigned)span->start_line, (unsigned)span->start_column);
  static const char head[] = "task crashed: ", mid[] = " at ";
  size_t code = strlen(outcome->code);
  size_t extra = breaks(name->data, name->bytes) + breaks(outcome->message, outcome->message_len);
  size_t len = agc_size_add(agc_size_add(sizeof head - 1 + code + sizeof mid - 1, name->bytes),
                            agc_size_add(agc_size_add((size_t)n, outcome->message_len), extra));
  char *text = agc_alloc_atomic(len);
  char *put = text;
  memcpy(put, head, sizeof head - 1);
  put += sizeof head - 1;
  memcpy(put, outcome->code, code);
  put += code;
  memcpy(put, mid, sizeof mid - 1);
  put += sizeof mid - 1;
  put = put_line(put, name->data, name->bytes);
  memcpy(put, at, (size_t)n);
  put += n;
  put_line(put, outcome->message, outcome->message_len);
  return agc_utf8_decode((const uint8_t *)text, len, "\xEF\xBF\xBD");
}

void agc_print_unobserved(FILE *err, uint64_t count, const agc_string *first, agc_style style) {
  if (style == AGC_STYLE_JSON) {
    fprintf(err, "{\"unobserved_crashes\":%" PRIu64 ",\"first\":", count);
    put_json(err, first->data, first->bytes);
    fputs("}\n", err);
  } else {
    fprintf(err, "%" PRIu64 " task %s not observed; first: ", count, count == 1 ? "crash was" : "crashes were");
    put_text(err, first->data, first->bytes);
    fputc('\n', err);
  }
  fflush(err);
}

void agc_print_flush_failed(FILE *err, const char *code, const char *message, size_t len, bool natives,
                            agc_style style) {
  const char *what = natives ? "native resources may not be freed" : "file data may not be written";
  if (style == AGC_STYLE_JSON)
    fprintf(err, "{\"flush_failed\":\"%s\",\"warning\":\"%s\"}\n", code, what);
  else
    fprintf(err, "agentica: %s: the flush failed (%s: %.*s)\n", what, code, (int)len, message);
  fflush(err);
}

void agc_print_native_missing(FILE *err, const char *library, const char *dir, agc_style style) {
  if (style == AGC_STYLE_JSON) {
    fputs("{\"native_missing\":", err);
    put_json(err, library, strlen(library));
    fputs(",\"lib_dir\":", err);
    put_json(err, dir, strlen(dir));
    fputs(",\"warning\":\"the program ran without this native library\"}\n", err);
  } else {
    fputs("agentica: the program ran without the native library ", err);
    put_text(err, library, strlen(library));
    fputs(" (not found there nor in ", err);
    put_text(err, dir, strlen(dir));
    fputs(")\n", err);
  }
  fflush(err);
}

void agc_print_flush_timeout(FILE *err, int64_t ms, bool files, bool natives, agc_style style) {
  const char *what = !natives ? "file data may not be written"
                     : files  ? "file data may not be written and native resources may not be freed"
                              : "native resources may not be freed";
  if (style == AGC_STYLE_JSON)
    fprintf(err, "{\"flush_timeout_ms\":%" PRId64 ",\"warning\":\"%s\"}\n", ms, what);
  else
    fprintf(err, "agentica: %s: the flush took longer than %" PRId64 " ms\n", what, ms);
  fflush(err);
}
