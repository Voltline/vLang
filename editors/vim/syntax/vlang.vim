" Vim syntax file
" Language: vLang (.vl)

if exists("b:current_syntax")
  finish
endif

let s:cpo_save = &cpo
set cpo&vim

syn keyword vlangConditional  if else select case default
syn keyword vlangRepeat       while for in
syn keyword vlangStatement    break continue return defer try spawn
syn keyword vlangKeyword      func let import extern extends override new delete
syn keyword vlangStructure    class enum nextgroup=vlangTypeName skipwhite
syn keyword vlangType         int i64 bool byte void float string
syn keyword vlangContainer    vector map deque queue channel
syn keyword vlangBoolean      true false
syn keyword vlangConstant     nil
syn keyword vlangSelf         this super
syn keyword vlangBuiltin      print println eprint eprintln len readln parse_int error exit push
syn keyword vlangReflect      typename fieldcount methodcount fieldname methodname invoke

syn match   vlangTypeName     "\h\w*" contained
syn match   vlangFunction     "\<\h\w*\ze\s*("
syn match   vlangFuncDecl     "\<func\s\+\zs\h\w*"
syn match   vlangOperator     "[-+*/%=<>!&|^~]=\?\|&&\|||\|<<=\?\|>>=\?"

syn match   vlangNumber       "\<\d\+\>"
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
syn cluster vlangExpr         contains=vlangString,vlangChar,vlangNumber,vlangFloat,vlangBoolean,vlangConstant,vlangSelf,vlangBuiltin,vlangFunction,vlangOperator,vlangType,vlangContainer,vlangParen
syn region  vlangParen        contained transparent start="(" end=")" contains=@vlangExpr

syn keyword vlangTodo         contained TODO FIXME XXX NOTE
syn region  vlangComment      start="//" end="$" contains=vlangTodo,@Spell
syn region  vlangComment      start="/\*" end="\*/" contains=vlangTodo,@Spell

hi def link vlangConditional  Conditional
hi def link vlangRepeat       Repeat
hi def link vlangStatement    Statement
hi def link vlangKeyword      Keyword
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
