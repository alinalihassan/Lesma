; Definitions and references for code navigation (GitHub, `tree-sitter tags`).

(class_declaration
  name: (identifier) @name) @definition.class

(trait_declaration
  name: (identifier) @name) @definition.interface

(enum_declaration
  name: (identifier) @name) @definition.class

(type_alias
  name: (identifier) @name) @definition.type

(class_body
  (function_declaration
    name: (identifier) @name) @definition.method)

(enum_body
  (function_declaration
    name: (identifier) @name) @definition.method)

(trait_body
  (function_declaration
    name: (identifier) @name) @definition.method)

(source_file
  (function_declaration
    name: (identifier) @name) @definition.function)

(export_statement
  (function_declaration
    name: (identifier) @name) @definition.function)

(call_expression
  function: (identifier) @name) @reference.call

(call_expression
  function: (member_expression
    property: (identifier) @name)) @reference.call

(import_statement
  module: (_) @name) @reference.module
