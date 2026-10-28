" Vim syntax file
" Language: kif (kobj interface language), see docs/kif-language.md
if exists('b:current_syntax')
  finish
endif

syn case match

syn match   kifComment      "#.*$" contains=kifTodo
syn keyword kifTodo         TODO FIXME XXX contained

" Verbatim blocks: header { ... } / code { ... }, closed by a '}' alone in column 1; body is highlighted as C.
unlet! b:current_syntax
syn include @kifC syntax/c.vim
unlet! b:current_syntax
" header/code are not keywords: the region start (matchgroup) colours them.
syn region kifVerbatim matchgroup=kifVerbatimKw start="^\s*\%(header\|code\)\s*{\s*$" end="^}\s*$" contains=@kifC keepend

syn match   kifString       +"[^"]*"+
syn match   kifInclude      "\%(\<include\>\s*\)\@<=<[^>]*>"

syn match   kifInterface    "\%(\<interface\>\s\+\)\@<=[a-z][a-z0-9_]*"
syn match   kifClassName    "\%(\<foreign\s\+class\>\s\+\)\@<=[a-z][a-z0-9_]*"
syn match   kifMethodName   "\%(\<method\>\s\+\)\@<=[a-z][a-z0-9_]*"
syn match   kifDefaultSym   "\%(\<default\>\s\+\)\@<=[A-Za-z_][A-Za-z0-9_]*"
syn match   kifParam        "\<[a-z][a-z0-9_]*\ze\s*:\%(:\)\@!"

" Generated from kiflang/ast.py by kif-editor/gen_syntax.py; do not edit the next four statements.
syn keyword kifKeyword      cxx_only self softc errno version driver implements static class register block
syn keyword kifKeyword      generic interface method default foreign
syn keyword kifKeyword      import include namespace
syn keyword kifStorage      ptr cptr fn span result cresult ref str const struct union enum
syn keyword kifType         void bool int i8 i16 i32 i64 u8 u16 u32 u64 usize isize cstr
syn match   kifOperator     "->\|::\|\*"

hi def link kifComment      Comment
hi def link kifTodo         Todo
hi def link kifString       String
hi def link kifInclude      String
hi def link kifKeyword      Keyword
hi def link kifVerbatimKw   PreProc
hi def link kifStorage      StorageClass
hi def link kifType         Type
hi def link kifInterface    Type
hi def link kifClassName    Type
hi def link kifMethodName   Function
hi def link kifDefaultSym   Function
hi def link kifParam        Identifier
hi def link kifOperator     Operator

let b:current_syntax = 'kif'
