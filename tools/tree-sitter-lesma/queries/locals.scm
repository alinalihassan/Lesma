; Scopes, definitions and references, for editors that highlight a name by what it refers to.

[
  (source_file)
  (block)
  (function_declaration)
  (lambda_expression)
  (class_body)
  (enum_body)
  (trait_body)
  (match_arm)
  (for_statement)
] @local.scope

(variable_declaration
  name: (identifier) @local.definition.var)

(parameter
  name: (identifier) @local.definition.parameter)

(for_statement
  name: (identifier) @local.definition.var)

(variant_pattern
  binding: (identifier) @local.definition.var)

(type_parameter
  name: (identifier) @local.definition.type)

(function_declaration
  name: (identifier) @local.definition.function)

(import_statement
  alias: (identifier) @local.definition.import)

(imported_name
  alias: (identifier) @local.definition.import)

(identifier) @local.reference
