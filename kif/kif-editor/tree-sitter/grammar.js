/// Tree-sitter grammar for kif (kobj interface language); see docs/kif-language.md.
/// Verbatim header/code blocks are lexed by an external scanner (a line that is only '}' ends the block) and injected as C.
module.exports = grammar({
  name: 'kif',

  extras: $ => [/\s/, $.comment],

  externals: $ => [$.verbatim_body],

  word: $ => $.identifier,

  rules: {
    source_file: $ => repeat($._item),

    _item: $ => choice(
      $.namespace_declaration,
      $.import_declaration,
      $.include_declaration,
      $.verbatim_block,
      $.interface_declaration,
      $.foreign_class_declaration,
    ),

    comment: _ => token(seq('#', /[^\n]*/)),

    namespace_declaration: $ => seq('namespace', $.identifier, repeat(seq('::', $.identifier)), ';'),
    import_declaration: $ => seq('import', $.string, ';'),
    include_declaration: $ => seq('include', choice($.string, $.system_path), ';'),

    // header { ... } / code { ... }: the body is raw text up to a line that is only '}' (see src/scanner.c).
    verbatim_block: $ => seq(
      field('kind', choice('header', 'code')),
      '{',
      optional($.verbatim_body),
      '}',
    ),

    interface_declaration: $ => seq(
      'interface',
      field('name', $.identifier),
      repeat($.interface_clause),
      '{',
      repeat($.method_declaration),
      '}',
    ),
    interface_clause: $ => choice(
      'cxx_only',
      seq('self', $.c_type),
      seq('softc', $.c_type),
    ),

    method_declaration: $ => seq(
      optional('static'),
      'method',
      field('name', $.identifier),
      '(',
      optional(seq($.parameter, repeat(seq(',', $.parameter)))),
      ')',
      '->',
      field('return_type', $._type),
      optional($.default_clause),
      ';',
    ),
    parameter: $ => seq(field('name', $.identifier), ':', field('type', $._type)),
    default_clause: $ => seq('default', optional(field('symbol', $.identifier))),

    foreign_class_declaration: $ => seq(
      'foreign', 'class', field('name', $.identifier),
      '{', repeat($._foreign_member), '}',
    ),
    _foreign_member: $ => choice(
      seq('driver', $.identifier, ';'),
      seq('softc', $.c_type, ';'),
      seq('implements', $.identifier, repeat(seq(',', $.identifier)), ';'),
    ),

    _type: $ => choice(
      $.builtin_type,
      seq(choice('ptr', 'cptr', 'span', 'result'), '<', $._type, '>'),
      seq('ref', '<', $.identifier, '>'),
      seq('fn', '(', optional(seq($._type, repeat(seq(',', $._type)))), ')', '->', $._type),
      $.c_type,
    ),
    builtin_type: _ => choice(
      'void', 'bool', 'int', 'i8', 'i16', 'i32', 'i64', 'u8', 'u16', 'u32', 'u64', 'usize', 'isize', 'cstr',
    ),
    c_type: $ => seq(
      optional('const'),
      optional(choice('struct', 'union', 'enum')),
      $.identifier,
      repeat('*'),
    ),

    // One token for kif names and C identifiers (a separate lowercase-only token would clash with the keyword word
    // token); the case rule for kif names is enforced by the generator, not by highlighting.
    identifier: _ => /[A-Za-z_][A-Za-z0-9_]*/,
    string: _ => /"[^"\n]*"/,
    system_path: _ => /<[^>\n]*>/,
  },
});
