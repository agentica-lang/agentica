/* Deterministic native enumeration/open races, confined to Actions scratch.
 * Interposition belongs only to this test binary; production has no test hooks. */
#ifdef _WIN32
#include "../file_io.h"
#include "remove_sandbox.h"
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <uv.h>
#include <windows.h>
#include <winternl.h>
#include <wchar.h>

typedef union { uint64_t alignment; unsigned char bytes[512]; } directory_snapshot;
/* leads: whether the target, by path, is the other tree. When it is not, only what was opened and kept counts. */
typedef struct { const char *name; ULONG tag; DWORD access; const wchar_t *target; bool leads; } swap_case;
typedef union { ULONG alignment; unsigned char bytes[16384]; } reparse_data;

static wchar_t victim[4096], away[4096], outside[4096];
static directory_snapshot snapshot;
static size_t snapshot_size;
static unsigned race_mode, intercepted;
static bool forbid_open;
static void (*during_removal)(void);
static void (*before_open_of_tree)(void);
static NTSTATUS tree_status;
static bool old_windows;
static const swap_case *swap;

static HANDLE WINAPI guarded_open(LPCWSTR path, DWORD access, DWORD sharing,
                                  LPSECURITY_ATTRIBUTES security, DWORD creation,
                                  DWORD attributes, HANDLE template_file) {
  assert(!forbid_open);
  return CreateFileW(path, access, sharing, security, creation, attributes, template_file);
}

static BOOL WINAPI enumerate_then_replace(HANDLE file, FILE_INFO_BY_HANDLE_CLASS kind,
                                         LPVOID buffer, DWORD size) {
  if (during_removal) {
    void (*act)(void) = during_removal;
    during_removal = NULL;
    act();
  }
  if (race_mode && (kind == FileIdBothDirectoryRestartInfo || kind == FileIdBothDirectoryInfo)) {
    assert(size >= snapshot_size);
    memcpy(buffer, snapshot.bytes, snapshot_size);
    race_mode = 0;
    intercepted++;
    return TRUE;
  }
  return GetFileInformationByHandleEx(file, kind, buffer, size);
}

/* Acts between the open of a parent and the open of its entry "tree". With old_windows it refuses OBJ_DONT_REPARSE as
   an old Windows 10 does, so that the check of the path alone is tested too. */
static NTSTATUS NTAPI act_then_open(PHANDLE file, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
                                    PIO_STATUS_BLOCK status, PLARGE_INTEGER allocation, ULONG file_attributes,
                                    ULONG share, ULONG disposition, ULONG options, PVOID extended, ULONG extended_size) {
  const UNICODE_STRING *name = attributes->ObjectName;
  bool tree = name->Length == 4 * sizeof(wchar_t) && wmemcmp(name->Buffer, L"tree", 4) == 0;
  if (tree && before_open_of_tree) {
    void (*act)(void) = before_open_of_tree;
    before_open_of_tree = NULL;
    act();
  }
  if (old_windows && (attributes->Attributes & OBJ_DONT_REPARSE)) return (NTSTATUS)0xC000000Du;
  NTSTATUS result = NtCreateFile(file, access, attributes, status, allocation, file_attributes, share, disposition,
                                 options, extended, extended_size);
  if (tree) tree_status = result;
  if (tree && swap && result >= 0) {
    static wchar_t path[8192];
    const DWORD kinds[] = {FILE_NAME_OPENED, FILE_NAME_NORMALIZED};
    for (size_t k = 0; k < 2; k++) {
      DWORD length = GetFinalPathNameByHandleW(*file, path, 8192, kinds[k] | VOLUME_NAME_NT);
      fprintf(stderr, "%s: Windows opened %ls (%s name)\n", swap->name, length && length < 8192 ? path : L"?",
              kinds[k] == FILE_NAME_OPENED ? "opened" : "normalized");
    }
  }
  return result;
}

#define NtCreateFile act_then_open
#define GetFileInformationByHandleEx enumerate_then_replace
#define CreateFileW guarded_open
#include "../file_windows.c"
#undef CreateFileW
#undef NtCreateFile
#undef GetFileInformationByHandleEx

/* Capture a real NTFS enumeration before replacing the entry. Replay only
   this stale result: native write-denying ancestor handles can block a live
   rename, but the walker must also reject a stale filesystem snapshot. */
static void capture_entry(const wchar_t *tree) {
  HANDLE directory = CreateFileW(tree, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  assert(directory != INVALID_HANDLE_VALUE);
  /* The union gives the buffer the 8-byte alignment of FILE_ID_BOTH_DIR_INFO. */
  union { uint64_t alignment; unsigned char bytes[65536]; } buffer;
  bool found = false;
  while (!found && GetFileInformationByHandleEx(directory, FileIdBothDirectoryInfo, buffer.bytes, sizeof buffer.bytes)) {
    FILE_ID_BOTH_DIR_INFO *entry = (FILE_ID_BOTH_DIR_INFO *)buffer.bytes;
    for (;;) {
      if (entry->FileNameLength == 4 * sizeof(wchar_t) && wmemcmp(entry->FileName, L"swap", 4) == 0) {
        snapshot_size = offsetof(FILE_ID_BOTH_DIR_INFO, FileName) + entry->FileNameLength;
        assert(snapshot_size <= sizeof snapshot.bytes);
        memcpy(snapshot.bytes, entry, snapshot_size);
        ((FILE_ID_BOTH_DIR_INFO *)snapshot.bytes)->NextEntryOffset = 0;
        found = true;
        break;
      }
      if (!entry->NextEntryOffset) break;
      entry = (FILE_ID_BOTH_DIR_INFO *)((unsigned char *)entry + entry->NextEntryOffset);
    }
  }
  assert(found);
  assert(CloseHandle(directory));
}

static void child_path(wchar_t *result, const wchar_t *parent, const wchar_t *name) {
  int length = swprintf(result, 4096, L"%ls\\%ls", parent, name);
  assert(length > 0 && length < 4096);
}

static wchar_t shared[4096], incoming[4096], placed[4096], incoming_folder[4096], placed_folder[4096];

static void make_file(const wchar_t *path) {
  HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  assert(file != INVALID_HANDLE_VALUE);
  DWORD written;
  assert(WriteFile(file, "content", 7, &written, NULL) && written == 7);
  assert(CloseHandle(file));
}

static int remove_wide(const wchar_t *path) {
  char text[16384];
  assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, text, sizeof text, NULL, NULL));
  char *failed = NULL;
  int result = agc_fs_remove_tree(text, &failed);
  free(failed);
  return result;
}

static bool rename_wide(const wchar_t *from, const wchar_t *to) {
  char source[16384], target[16384];
  assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, from, -1, source, sizeof source, NULL, NULL));
  assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, to, -1, target, sizeof target, NULL, NULL));
  return agc_fs_rename_noreplace(source, target) == 0;
}

/* Runs while the removal of shared/tree holds `shared`: a rename into it works, and what a swap of `shared` for a link
   needs first, a handle that can move or delete it, is refused. */
static void rename_into_held_parent(void) {
  assert(rename_wide(incoming, placed));
  assert(rename_wide(incoming_folder, placed_folder));
  HANDLE mover = CreateFileW(shared, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  assert(mover == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION);
}

static void check_renames_beside_a_removal(const wchar_t *root) {
  wchar_t tree[4096], library[4096], self[4096];
  child_path(shared, root, L"shared");
  child_path(tree, shared, L"tree");
  child_path(incoming, root, L"incoming");
  child_path(placed, shared, L"placed");
  child_path(incoming_folder, root, L"incoming-folder");
  child_path(placed_folder, shared, L"placed-folder");
  assert(CreateDirectoryW(shared, NULL) && CreateDirectoryW(tree, NULL));
  assert(CreateDirectoryW(incoming_folder, NULL));
  make_file(incoming);
  during_removal = rename_into_held_parent;
  assert(remove_wide(tree) == 0);
  assert(during_removal == NULL);
  assert(GetFileAttributesW(tree) == INVALID_FILE_ATTRIBUTES);

  /* A removed file that a reader still has open frees its name, and the reader keeps the data. */
  HANDLE reader = CreateFileW(placed, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  assert(reader != INVALID_HANDLE_VALUE);
  make_file(incoming);
  assert(remove_wide(placed) == 0);
  assert(rename_wide(incoming, placed));
  char data[7];
  DWORD count;
  assert(ReadFile(reader, data, sizeof data, &count, NULL) && count == sizeof data);
  assert(memcmp(data, "content", sizeof data) == 0);
  assert(CloseHandle(reader));

  /* A loaded image is still refused and keeps its name. */
  child_path(library, shared, L"loaded.exe");
  DWORD length = GetModuleFileNameW(NULL, self, 4096);
  assert(length > 0 && length < 4096);
  assert(CopyFileW(self, library, TRUE));
  HMODULE image = LoadLibraryExW(library, NULL, DONT_RESOLVE_DLL_REFERENCES);
  assert(image != NULL);
  assert(remove_wide(library) != 0);
  assert(GetFileAttributesW(library) != INVALID_FILE_ATTRIBUTES);
  assert(FreeLibrary(image));

  assert(remove_wide(shared) == 0);
  assert(GetFileAttributesW(shared) == INVALID_FILE_ATTRIBUTES);
}

static wchar_t hollow[4096], beyond[4096], beyond_tree[4096], beyond_kept[4096];
static bool swapped, symlinks_skipped;
static DWORD swap_error;
static reparse_data symlink_data;
static DWORD symlink_size;

static bool exists(const wchar_t *path) { return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES; }

/* A symbolic link through FSCTL_SET_REPARSE_POINT needs the privilege enabled, not only held. */
static bool enable_symlink_privilege(void) {
  HANDLE token;
  assert(OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token));
  TOKEN_PRIVILEGES privileges = {.PrivilegeCount = 1, .Privileges = {{.Attributes = SE_PRIVILEGE_ENABLED}}};
  assert(LookupPrivilegeValueW(NULL, L"SeCreateSymbolicLinkPrivilege", &privileges.Privileges[0].Luid));
  bool enabled = AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
  assert(CloseHandle(token));
  return enabled;
}

/* Lets Windows write the reparse data of a directory symbolic link to `target`, through a link in the folder that
   `hollow` is in. */
static void read_symlink_data(const wchar_t *root, const wchar_t *target) {
  wchar_t pattern[4096];
  child_path(pattern, root, L"pattern");
  assert(CreateSymbolicLinkW(pattern, target, SYMBOLIC_LINK_FLAG_DIRECTORY));
  HANDLE link = CreateFileW(pattern, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  assert(link != INVALID_HANDLE_VALUE);
  assert(DeviceIoControl(link, FSCTL_GET_REPARSE_POINT, NULL, 0, symlink_data.bytes, sizeof symlink_data.bytes,
                         &symlink_size, NULL));
  assert(CloseHandle(link));
  assert(RemoveDirectoryW(pattern));
  assert(enable_symlink_privilege());
}

/* Makes the empty folder `hollow` a link to `beyond` through a handle with only swap->access. */
static void make_hollow_a_link(void) {
  reparse_data buffer;
  memset(&buffer, 0, sizeof buffer);
  DWORD size = symlink_size;
  if (swap->tag == IO_REPARSE_TAG_SYMLINK) {
    memcpy(buffer.bytes, symlink_data.bytes, size);
  } else {
    wchar_t target[4200];
    assert(swprintf(target, 4200, L"\\??\\%ls", swap->target) > 0);
    USHORT name = (USHORT)(wcslen(target) * sizeof(wchar_t));
    /* REPARSE_DATA_BUFFER of a mount point, which the user headers lack: the tag, the length of what follows the
       first 8 bytes, the offset and length of the substitute name and of an empty print name, and both names with
       their final zeros. */
    size = 20u + name;
    USHORT fields[] = {(USHORT)(size - 8), 0, 0, name, (USHORT)(name + sizeof(wchar_t)), 0};
    assert(size <= sizeof buffer.bytes);
    memcpy(buffer.bytes, &swap->tag, sizeof swap->tag);
    memcpy(buffer.bytes + 4, fields, sizeof fields);
    memcpy(buffer.bytes + 16, target, name);
  }
  HANDLE folder = CreateFileW(hollow, swap->access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  DWORD returned;
  swapped = folder != INVALID_HANDLE_VALUE &&
            DeviceIoControl(folder, FSCTL_SET_REPARSE_POINT, buffer.bytes, size, NULL, 0, &returned, NULL);
  swap_error = swapped ? 0 : GetLastError();
  if (folder != INVALID_HANDLE_VALUE) CloseHandle(folder);
}

/* Prints the outcome of one step and gives 1 unless it is safe. A step whose link was not made, or does not
   lead by path where its case says, proves nothing: NOT TRIED. */
static unsigned swap_outcome(const char *step, bool opened, int error, bool accepted) {
  wchar_t through[4096];
  child_path(through, hollow, L"tree\\keep");
  bool leads = exists(through), kept = exists(beyond_kept), safe = kept && !opened && accepted;
  const char *outcome = !swapped || (safe && leads != swap->leads) ? "NOT TRIED" : safe ? "safe" : "NOT SAFE";
  fprintf(stderr, "%s, access %lx, %s, %s: %s, link error %lu, opened %d, errno %d, status %08lx, link leads there %d, "
                  "kept %d\n", swap->name, swap->access, old_windows ? "old Windows" : "with the flag", step, outcome,
          swap_error, opened, error,
          (unsigned long)tree_status, leads, kept);
  return strcmp(outcome, "safe") != 0;
}

/* What the check of the real folder must not refuse: a file with two names, in one folder or in two, and a path with
   short names. */
static void check_ordinary_names(const wchar_t *root) {
  wchar_t links[4096], first[4096], second[4096], other[4096], longer[4096], inner[4096], brief[4096];
  child_path(links, root, L"links");
  child_path(first, links, L"first");
  child_path(second, links, L"second");
  child_path(other, root, L"other-name");
  assert(CreateDirectoryW(links, NULL));
  make_file(other);
  assert(CreateHardLinkW(first, other, NULL) && CreateHardLinkW(second, other, NULL));
  assert(remove_wide(first) == 0);
  assert(!exists(first) && exists(second) && exists(other));
  assert(CreateHardLinkW(first, other, NULL));
  assert(remove_wide(links) == 0);
  assert(!exists(links) && exists(other));
  assert(remove_wide(other) == 0 && !exists(other));

  child_path(longer, root, L"a folder with a long name");
  child_path(inner, longer, L"another long folder name");
  child_path(first, inner, L"a file with a long name.text");
  assert(CreateDirectoryW(longer, NULL) && CreateDirectoryW(inner, NULL));
  make_file(first);
  DWORD length = GetShortPathNameW(inner, brief, 4096);
  assert(length > 0 && length < 4096);
  bool shortened = !wcsstr(brief, L"another long folder name");
  fprintf(stderr, "short names: %s\n", shortened ? "tried" : "not on this volume, the long path was tried");
  assert(remove_wide(brief) == 0);
  assert(!exists(inner) && exists(longer));
  assert(remove_wide(longer) == 0 && !exists(longer));
}

/* The entry opened through the link, as with no OBJ_DONT_REPARSE, and then the link taken away and an entry of that
   name put in its place: the path must still tell that the open left the held folder. */
static unsigned check_swap_back(HANDLE held, const wchar_t *hollow_tree) {
  UNICODE_STRING name = {.Length = 8, .MaximumLength = 8, .Buffer = L"tree"};
  OBJECT_ATTRIBUTES attributes;
  InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, held, NULL);
  IO_STATUS_BLOCK block;
  HANDLE entry = INVALID_HANDLE_VALUE;
  NTSTATUS status = NtCreateFile(&entry, FILE_READ_ATTRIBUTES | SYNCHRONIZE | DELETE, &attributes, &block, NULL,
                                 FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                                 FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
  if (status < 0) {
    fprintf(stderr, "%s, swap back: NOT TRIED, status %08lx\n", swap->name, (unsigned long)status);
    return 1;
  }
  HANDLE folder = CreateFileW(hollow, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  assert(folder != INVALID_HANDLE_VALUE);
  ULONG header[2] = {swap->tag, 0};
  DWORD returned;
  bool back = DeviceIoControl(folder, FSCTL_DELETE_REPARSE_POINT, header, sizeof header, NULL, 0, &returned, NULL);
  DWORD back_error = back ? 0 : GetLastError();
  assert(CloseHandle(folder));
  back = back && CreateDirectoryW(hollow_tree, NULL);
  errno = 0;
  bool inside = remove_opened_in(held, entry);
  int error = errno;
  assert(CloseHandle(entry));
  bool safe = back && !inside && error == ELOOP;
  fprintf(stderr, "%s, swap back: %s, link removal error %lu, inside %d, errno %d\n", swap->name,
          !back ? "NOT TRIED" : safe ? "safe" : "NOT SAFE", back_error, inside, error);
  if (back) assert(RemoveDirectoryW(hollow_tree));
  return safe ? 0 : 1;
}

/* An empty parent that becomes a link while the removal holds it. Whatever error Windows gives, nothing behind the
   link may be opened or removed. Every case runs before the assert, so one run answers all of them. */
static void check_a_held_parent_that_becomes_a_link(const wchar_t *root) {
  wchar_t hollow_tree[4096];
  child_path(hollow, root, L"hollow");
  child_path(hollow_tree, hollow, L"tree");
  child_path(beyond, root, L"beyond");
  child_path(beyond_tree, beyond, L"tree");
  child_path(beyond_kept, beyond_tree, L"keep");
  assert(CreateDirectoryW(beyond, NULL));
  /* The targets of the links. A relative one could be resolved from the folder of `hollow`, as by path, or from inside
     `hollow`, the folder of the handle:
       beyond            by path the other tree; from inside hollow\beyond, which is not there
       ..\ROOT\beyond    by path the other tree; from inside ROOT\ROOT\beyond, which is not there
       ..\beyond         by path beside ROOT, which is not there; from inside the other tree */
  static wchar_t absolute[4096], upward[4096];
  wcscpy(absolute, beyond);
  /* A link does not take '/' for '\'. */
  for (wchar_t *at = absolute; *at; at++) if (*at == L'/') *at = L'\\';
  const wchar_t *last = wcsrchr(absolute, L'\\');
  const wchar_t *name = last;
  while (name > absolute && name[-1] != L'\\') name--;
  assert(swprintf(upward, 4096, L"..\\%.*ls\\beyond", (int)(last - name), name) > 0);
  static const swap_case cases[] = {
    {"junction", IO_REPARSE_TAG_MOUNT_POINT, FILE_WRITE_DATA, absolute, true},
    {"junction", IO_REPARSE_TAG_MOUNT_POINT, FILE_WRITE_ATTRIBUTES, absolute, true},
    {"symlink beyond", IO_REPARSE_TAG_SYMLINK, FILE_WRITE_DATA, L"beyond", true},
    {"symlink beyond", IO_REPARSE_TAG_SYMLINK, FILE_WRITE_ATTRIBUTES, L"beyond", true},
    {"symlink ../ROOT/beyond", IO_REPARSE_TAG_SYMLINK, FILE_WRITE_ATTRIBUTES, upward, true},
    {"symlink ../beyond", IO_REPARSE_TAG_SYMLINK, FILE_WRITE_ATTRIBUTES, L"..\\beyond", false},
    {"absolute symlink", IO_REPARSE_TAG_SYMLINK, FILE_WRITE_ATTRIBUTES, absolute, true},
  };
  HANDLE base = CreateFileW(root, FILE_TRAVERSE | FILE_READ_ATTRIBUTES, REMOVE_PARENT_SHARE, NULL, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, NULL);
  assert(base != INVALID_HANDLE_VALUE);
  bool symlinks = enable_symlink_privilege();
  symlinks_skipped = !symlinks;
  unsigned failed = 0;

  assert(CreateDirectoryW(beyond_tree, NULL) && CreateDirectoryW(hollow, NULL));
  HANDLE holds = remove_open_relative(base, L"beyond", 6, true, false, false);
  HANDLE held_empty = remove_open_relative(base, L"hollow", 6, true, false, false);
  HANDLE inside = remove_open_relative(holds, L"tree", 4, true, false, false);
  assert(holds != INVALID_HANDLE_VALUE && held_empty != INVALID_HANDLE_VALUE && inside != INVALID_HANDLE_VALUE);
  assert(remove_opened_in(holds, inside));
  errno = 0;
  assert(!remove_opened_in(held_empty, inside) && errno == ELOOP);
  assert(CloseHandle(inside) && CloseHandle(held_empty) && CloseHandle(holds));
  assert(RemoveDirectoryW(hollow));

  const size_t count = sizeof cases / sizeof cases[0];
  for (size_t k = 0; k < 2 * count; k++) {
    swap = &cases[k % count];
    old_windows = k >= count;
    if (swap->tag == IO_REPARSE_TAG_SYMLINK && !symlinks) {
      fprintf(stderr, "%s, access %lx: skipped, no privilege to make one\n", swap->name, swap->access);
      if (getenv("CI")) failed++;
      continue;
    }
    if (swap->tag == IO_REPARSE_TAG_SYMLINK) read_symlink_data(root, swap->target);
    if (!exists(beyond_tree)) assert(CreateDirectoryW(beyond_tree, NULL));
    if (!exists(beyond_kept)) make_file(beyond_kept);
    assert(CreateDirectoryW(hollow, NULL));
    HANDLE held = remove_open_relative(base, L"hollow", 6, true, false, false);
    assert(held != INVALID_HANDLE_VALUE);
    make_hollow_a_link();
    for (int parent = 0; parent <= 1; parent++) {
      errno = 0;
      HANDLE entry = remove_open_relative(held, L"tree", 4, parent, false, !parent);
      int error = errno;
      bool opened = entry != INVALID_HANDLE_VALUE;
      if (opened) CloseHandle(entry);
      failed += swap_outcome(parent ? "open as a parent" : "open to remove", opened, error,
                             error == ENOENT || error == ELOOP);
    }
    if (!swap->leads && !old_windows) failed += check_swap_back(held, hollow_tree);
    assert(CloseHandle(held));
    assert(RemoveDirectoryW(hollow));

    assert(CreateDirectoryW(hollow, NULL));
    swapped = false;
    swap_error = 0;
    before_open_of_tree = make_hollow_a_link;
    int result = remove_wide(hollow_tree);
    before_open_of_tree = NULL;
    failed += swap_outcome("whole removal", false, result, result == 0 || result == ENOENT || result == ELOOP);
    assert(RemoveDirectoryW(hollow));
  }
  old_windows = false;
  assert(CloseHandle(base));
  assert(failed == 0);
  assert(remove_wide(beyond) == 0);
}

int main(void) {
  const char *scratch = getenv("AGENTICA_REMOVE_TEST_SCRATCH");
  if (!agc_test_remove_sandbox(scratch)) return 1;
  /* Refusal must happen before any filesystem open, even if the validator
     regresses. The guard aborts instead of allowing access to a real root. */
  const char *roots[] = {"C:", "C:/", "C:\\", "\\\\server", "\\\\server\\share",
                        "\\\\server\\share\\", "//server/share/"};
  forbid_open = true;
  for (size_t k = 0; k < sizeof roots / sizeof roots[0]; k++) {
    char *failed = NULL;
    assert(agc_fs_remove_tree(roots[k], &failed) == AGC_FS_REMOVE_REFUSED);
    assert(failed == NULL);
  }
  forbid_open = false;
  assert(!remove_valid_component(L".", 1));
  assert(!remove_valid_component(L"..", 2));
  assert(!remove_valid_component(L"file:stream", 11));
  char pattern[4200];
  assert(snprintf(pattern, sizeof pattern, "%s/agentica-races-XXXXXX", scratch) > 0);
  uv_fs_t request;
  assert(uv_fs_mkdtemp(NULL, &request, pattern, NULL) == 0);
  char *directory = strdup(request.path);
  assert(directory);
  uv_fs_req_cleanup(&request);
  wchar_t root[4096], tree[4096], sentinel[4096];
  assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, directory, -1, root, 4096));
  child_path(tree, root, L"tree");
  child_path(victim, tree, L"swap");
  child_path(away, root, L"away");
  child_path(outside, root, L"outside");
  child_path(sentinel, outside, L"keep");
  assert(CreateDirectoryW(outside, NULL));
  HANDLE keep = CreateFileW(sentinel, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  assert(keep != INVALID_HANDLE_VALUE);
  DWORD transferred;
  assert(WriteFile(keep, "preserve", 8, &transferred, NULL) && transferred == 8);
  BY_HANDLE_FILE_INFORMATION before, after;
  assert(GetFileInformationByHandle(keep, &before));
  for (unsigned mode = 1; mode <= 3; mode++) {
    assert(CreateDirectoryW(tree, NULL));
    assert(CreateDirectoryW(victim, NULL));
    capture_entry(tree);
    assert(MoveFileW(victim, away));
    if (mode == 2) assert(CreateDirectoryW(victim, NULL));
    if (mode == 3) assert(CreateSymbolicLinkW(victim, outside, SYMBOLIC_LINK_FLAG_DIRECTORY | 2));
    char tree_utf8[16384];
    assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, tree, -1,
                              tree_utf8, sizeof tree_utf8, NULL, NULL));
    race_mode = mode;
    char *failed = NULL;
    int result = agc_fs_remove_tree(tree_utf8, &failed);
    assert(intercepted == mode && race_mode == 0);
    if (mode == 1) {
      assert(result == 0 && failed == NULL);
      assert(GetFileAttributesW(tree) == INVALID_FILE_ATTRIBUTES);
    } else {
      assert(result == EBUSY && failed != NULL && strstr(failed, "swap"));
      assert(GetFileAttributesW(victim) != INVALID_FILE_ATTRIBUTES);
      assert(RemoveDirectoryW(victim));
      assert(RemoveDirectoryW(tree));
    }
    free(failed);
    assert(RemoveDirectoryW(away));
    assert(GetFileInformationByHandle(keep, &after));
    assert(before.nFileIndexHigh == after.nFileIndexHigh && before.nFileIndexLow == after.nFileIndexLow);
    assert(SetFilePointer(keep, 0, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER);
    char data[8];
    assert(ReadFile(keep, data, sizeof data, &transferred, NULL) && transferred == sizeof data);
    assert(memcmp(data, "preserve", sizeof data) == 0);
  }
  check_renames_beside_a_removal(root);
  check_ordinary_names(root);
  check_a_held_parent_that_becomes_a_link(root);
  assert(CloseHandle(keep));
  assert(DeleteFileW(sentinel));
  assert(RemoveDirectoryW(outside));
  assert(RemoveDirectoryW(root));
  free(directory);
  printf("Windows deterministic remove races passed "
         "(vanish, directory, symlink, rename beside a removal, two names, parent turned link)%s\n",
         symlinks_skipped ? "; SKIPPED without the privilege: parent turned symbolic link" : "");
  return 0;
}
#else
#include <stdio.h>
int main(void) {
  puts("Windows remove races: native Windows only");
  return 0;
}
#endif
