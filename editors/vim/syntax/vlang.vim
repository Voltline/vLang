" Vim syntax file
" Language: vLang (.vl)

if exists("b:current_syntax")
  finish
endif

let s:cpo_save = &cpo
set cpo&vim

syn keyword vlangConditional  if else select match case default
syn keyword vlangRepeat       while for in
syn keyword vlangStatement    break continue return defer try spawn async await delete
syn keyword vlangKeyword      func let import extern export extends implements override operator new weak asm unsafe
syn keyword vlangStorage      pub const readonly
syn keyword vlangStructure    class struct union enum interface nextgroup=vlangTypeName skipwhite
syn keyword vlangType         int i8 i16 i32 i64 isize u8 u16 u32 u64 usize bool byte void float f32 f64 string
syn keyword vlangContainer    vector map deque queue channel span rawptr atomic mutex rwlock condvar once cancel_token simd
syn keyword vlangBoolean      true false
syn keyword vlangConstant     nil
syn keyword vlangSelf         this super
syn keyword vlangBuiltin      print println eprint eprintln readln parse_int error addr_of
syn keyword vlangReflect      typename sizeof alignof offsetof fieldcount methodcount fieldname methodname invoke
" Attributes and conditional compilation: @if(...), @packed, @align(n), @section(...), @link_name(...)
syn match   vlangAttribute    "@\h\w*"
" import a.b as c;  (as is only a keyword here)
syn match   vlangImportAs     "\%(\<import\s\+[A-Za-z0-9_.]\+\s\+\)\@<=as\>"

syn match   vlangTypeName     "\h\w*" contained
syn match   vlangFunction     "\<\h\w*\ze\s*("
syn match   vlangFuncDecl     "\<func\s\+\zs\h\w*"
" 具名实参与形参的名字：f(a, size: 2)、func f(size: int = 8)
syn match   vlangLabel        "\%([(,]\s*\)\@<=\h\w*\ze\s*:[^:]"
syn match   vlangOperator     "[-+*/%=<>!&|^~]=\?\|&&\|||\|<<=\?\|>>=\?\|->\|\.\.\."

syn match   vlangNumber       "\<\d[0-9_]*\>"
syn match   vlangNumber       "\<0[xX]\x[0-9a-fA-F_]*\>"
syn match   vlangNumber       "\<0[bB][01][01_]*\>"
syn match   vlangNumber       "\<0[oO]\o[0-7_]*\>"
syn match   vlangFloat        "\<\d\+\.\d*\>\|\.\d\+\>"

syn match   vlangEscape       contained "\\[nrt0\\'\"]\|\\x\x\x"
syn match   vlangBadEscape    contained "\\[^nrt0\\'\"x]"
syn region  vlangString       start=+"+ skip=+\\\\\|\\"+ end=+"+ contains=vlangEscape,vlangBadEscape,@Spell
syn match   vlangChar         "'\%([^'\\]\|\\[nrt0\\'\"]\|\\x\x\x\)'" contains=vlangEscape

" f"..{expr}.." strings: {{ and }} are braces, {expr:spec} formats an expression.
syn region  vlangFString      matchgroup=vlangFStringDelim start=+\<f"+ skip=+\\\\\|\\"+ end=+"+ contains=vlangEscape,vlangFBraces,vlangInterp,@Spell
syn match   vlangFBraces      contained "{{\|}}"
syn region  vlangInterp       contained matchgroup=vlangInterpDelim start="{\ze[^{]" end="}" contains=vlangFSpec,@vlangExpr
syn match   vlangFSpec        contained ":[^}\"]*\ze}"
syn cluster vlangExpr         contains=vlangFString,vlangString,vlangChar,vlangNumber,vlangFloat,vlangBoolean,vlangConstant,vlangSelf,vlangBuiltin,vlangFunction,vlangOperator,vlangType,vlangContainer,vlangParen
syn region  vlangParen        contained transparent start="(" end=")" contains=@vlangExpr

syn keyword vlangTodo         contained TODO FIXME XXX NOTE
syn region  vlangComment      start="//" end="$" contains=vlangTodo,@Spell
syn region  vlangComment      start="/\*" end="\*/" contains=vlangTodo,@Spell

hi def link vlangConditional  Conditional
hi def link vlangRepeat       Repeat
hi def link vlangStatement    Statement
hi def link vlangKeyword      Keyword
hi def link vlangStorage      StorageClass
hi def link vlangAttribute    PreProc
hi def link vlangImportAs     Keyword
hi def link vlangStructure    Structure
hi def link vlangType         Type
hi def link vlangContainer    Type
hi def link vlangTypeName     Typedef
hi def link vlangBoolean      Boolean
hi def link vlangConstant     Constant
hi def link vlangSelf         Special
hi def link vlangBuiltin      Function
hi def link vlangReflect      Special
hi def link vlangFunction     Function
hi def link vlangFuncDecl     Function
hi def link vlangLabel        Identifier
hi def link vlangOperator     Operator
hi def link vlangNumber       Number
hi def link vlangFloat        Float
hi def link vlangString       String
hi def link vlangFString      String
hi def link vlangFStringDelim String
hi def link vlangChar         Character
hi def link vlangEscape       SpecialChar
hi def link vlangBadEscape    Error
hi def link vlangFBraces      SpecialChar
hi def link vlangInterpDelim  Delimiter
hi def link vlangFSpec        SpecialChar
hi def link vlangTodo         Todo
hi def link vlangComment      Comment

let b:current_syntax = "vlang"

let &cpo = s:cpo_save
unlet s:cpo_save
