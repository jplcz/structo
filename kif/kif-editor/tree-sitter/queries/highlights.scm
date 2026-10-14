; Highlight queries for kif (Neovim, Helix, Zed).
(comment) @comment

["namespace" "import" "include" "interface" "foreign" "class" "driver" "implements"
 "method" "static" "default" "cxx_only" "self" "softc"] @keyword

["header" "code"] @keyword.directive

["ptr" "cptr" "span" "result" "ref" "fn" "const" "struct" "union" "enum"] @type.builtin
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
