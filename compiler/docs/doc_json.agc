## The JSON form of `agentica doc`. Each key means the same wherever it appears:
## `doc` is the whole text of the `##` block or null, `summary` its first paragraph or null, `span` the declaration
## with its `file`, every type a string as written. `agentica outline` writes its items with `item_json` too.

import Convert from "../analysis/convert"
import Model from "../analysis/model"
import DiagnosticJson from "../diagnostics/diagnostic_json"
import DiagnosticModel from "../diagnostics/diagnostic_model"
import DocModel from "doc_model"

## The object `{module, doc, items}` of a documented module. `module` is the path as the user typed it, and the `file`
## of each span.
def json(module: String, documented: DocModel.Module) -> JSON.Value
  items = documented.items.map do |item: DocModel.Item| item_json(module, Convert.item(item), false) end
  JSON.object({
    "module": JSON.from(module),
    "doc": text_json(Convert.text(documented.doc)),
    "items": JSON.array(items),
  })
end

## `{kind, name, signature, summary, doc, span}` and, by kind, the parameters and the result, the fields (the public
## ones) and `private_fields` or the variants, or the `items` of a module block. `located` adds what `agentica outline`
## lists: `exported` and the `name_span` of the item and of each field or variant, and the `derived` methods of a
## struct.
def item_json(module: String, item: Model.Item, located: Bool) -> JSON.Value
  fields: Map[String, JSON.Value] = {
    "kind": JSON.from(item.kind),
    "name": JSON.from(item.name),
    "signature": JSON.from(item.signature),
    "summary": text_json(item.summary),
    "doc": text_json(item.doc),
    "span": span_json(module, item.range),
  }

  if located
    fields = fields.put("exported", JSON.from(item.exported))
    fields = fields.put("name_span", span_json(module, item.name_range))
  end

  if item.kind == "function"
    fields = fields.put(
      "parameters",
      JSON.array(item.parameters.map do |parameter: Model.Parameter| parameter_json(parameter) end),
    )

    fields = fields.put("result", JSON.from(item.result))
  elsif item.kind == "struct"
    members_json = item.fields.map do |member: Model.Field| field_json(module, member, located) end
    fields = fields.put("fields", JSON.array(members_json))
    fields = fields.put("private_fields", JSON.from(item.private_range.size > 0))
    if located
      fields = fields.put("derived", JSON.array(item.derived.map do |found: Model.Derived| derived_json(found) end))
    end
  elsif item.kind == "enum"
    variants_json = item.variants.map do |variant: Model.Variant| variant_json(module, variant, located) end
    fields = fields.put("variants", JSON.array(variants_json))
  elsif item.kind == "module"
    items_json = item.items.map do |inner: Model.Item| item_json(module, inner, located) end
    fields = fields.put("items", JSON.array(items_json))
  end

  JSON.object(fields)
end

## The object of `agentica help std/MODULE.NAME --json`: the fields `help NAME --json` has for a builtin that apply
## (`name`, `arity`, `parameters`, `result`, `signature`, `description` as the whole doc or null), `summary`, `kind`
## and `module`, and the `fields` of a struct or the `variants` of an enum. It has no span and no `effects`.
def help_json(module: String, item: Model.Item) -> JSON.Value
  fields: Map[String, JSON.Value] = {
    "name": JSON.from(item.name),
    "kind": JSON.from(item.kind),
    "module": JSON.from(module),
    "signature": JSON.from(item.signature),
    "description": text_json(item.doc),
    "summary": text_json(item.summary),
  }

  if item.kind == "function"
    fields = fields.put("arity", JSON.from(item.parameters.size))
    fields = fields.put(
      "parameters",
      JSON.array(item.parameters.map do |parameter: Model.Parameter| parameter_json(parameter) end),
    )

    fields = fields.put("result", JSON.from(item.result))
  elsif item.kind == "struct"
    members_json = item.fields.map do |member: Model.Field| field_json(module, member, false) end
    fields = fields.put("fields", JSON.array(members_json))
    fields = fields.put("private_fields", JSON.from(item.private_range.size > 0))
  elsif item.kind == "enum"
    variants_json = item.variants.map do |variant: Model.Variant| variant_json(module, variant, false) end
    fields = fields.put("variants", JSON.array(variants_json))
  end

  JSON.object(fields)
end

## `{file, range}`: the two keys a diagnostic puts at its top level, in an object of their own.
def span_json(module: String, range: DiagnosticModel.Region) -> JSON.Value
  JSON.object({"file": JSON.from(module), "range": DiagnosticJson.range(range)})
end

## The text, or null when it is empty.
def text_json(text: String) -> JSON.Value
  return JSON.null() if text == ""

  JSON.from(text)
end

private

def parameter_json(parameter: Model.Parameter) -> JSON.Value
  JSON.object({
    "name": JSON.from(parameter.name),
    "type": JSON.from(parameter.type),
    "default": text_json(parameter.default),
  })
end

# `{name, kind, group, signature}` of a derived method.
def derived_json(found: Model.Derived) -> JSON.Value
  JSON.object({
    "name": JSON.from(found.name),
    "kind": JSON.from(found.kind),
    "group": JSON.from(found.group),
    "signature": JSON.from(found.signature),
  })
end

def field_json(module: String, field: Model.Field, located: Bool) -> JSON.Value
  fields: Map[String, JSON.Value] = {
    "name": JSON.from(field.name),
    "type": JSON.from(field.type),
    "default": text_json(field.default),
    "doc": text_json(field.doc),
  }

  if located
    fields = fields.put("name_span", span_json(module, field.name_range))
  end

  JSON.object(fields)
end

def variant_json(module: String, variant: Model.Variant, located: Bool) -> JSON.Value
  payload = variant.payload.map do |type: String| JSON.from(type) end
  fields: Map[String, JSON.Value] = {
    "name": JSON.from(variant.name),
    "payload": JSON.array(payload),
    "doc": text_json(variant.doc),
  }

  if located
    fields = fields.put("name_span", span_json(module, variant.name_range))
  end

  JSON.object(fields)
end
