; Highlight queries for kif (Neovim, Helix, Zed).
(comment) @comment

["interface" "foreign" "import" "include" "namespace" "cxx_only" "self" "softc" "errno" "version"
 "driver" "implements" "method" "static" "default" "class"] @keyword

["header" "code"] @keyword.directive

["ptr" "cptr" "fn" "span" "result" "cresult" "ref" "str" "const" "struct" "union" "enum"] @type.builtin
(builtin_type) @type.builtin

["->" "::" "*"] @operator
["(" ")" "{" "}" "<" ">"] @punctuation.bracket
["," ";" ":"] @punctuation.delimiter

(string) @string
(system_path) @string

(interface_declaration name: (identifier) @type)
(foreign_class_declaration name: (identifier) @type)
(method_declaration name: (identifier) @function.method)
(default_clause symbol: (identifier) @function)
(parameter name: (identifier) @variable.parameter)
(c_type (identifier) @type)
(namespace_declaration (identifier) @module)

(enum_declaration name: (identifier) @type)
(struct_declaration name: (identifier) @type)
(enumerator name: (identifier) @constant)
(field_declaration name: (identifier) @variable.member)
(number) @number
["positive" "negative"] @constant.builtin
