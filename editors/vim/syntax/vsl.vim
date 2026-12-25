" Vim syntax file
" Language: Vitra Shader Language (.vsl)

if exists("b:current_syntax")
  finish
endif

let s:cpo_save = &cpo
set cpo&vim

syn keyword vslConditional  if else
syn keyword vslRepeat       for while
syn keyword vslStatement    return break continue discard
syn keyword vslKeyword      func let
syn keyword vslStorage      const uniform texture in out varying
syn keyword vslBoolean      true false
syn keyword vslType         f32 i32 u32 bool void vec2 vec3 vec4 ivec2 ivec3 ivec4 mat4 sampler2D
syn keyword vslBuiltinVar   vertex_index instance_index frag_coord front_facing
syn keyword vslBuiltin      dot cross normalize length clamp mix max min pow sqrt abs sin cos floor fract reflect smoothstep sample

" Shader stage attributes: @vertex, @fragment, @compute
syn match   vslAttribute    "@\%(vertex\|fragment\|compute\)\>"

syn match   vslFunction     "\<\h\w*\ze\s*("
syn match   vslFuncDecl     "\<func\s\+\zs\h\w*"
syn match   vslSwizzle      "\.\%([xyzw]\{1,4\}\|[rgba]\{1,4\}\)\>"
syn match   vslOperator     "[-+*/%=<>!&|^~]=\?\|&&\|||\|<<=\?\|>>=\?\|->"

syn match   vslNumber       "\<\d[0-9_]*[uU]\?\>"
syn match   vslNumber       "\<0[xX]\x[0-9a-fA-F_]*[uU]\?\>"
syn match   vslNumber       "\<0[bB][01][01_]*[uU]\?\>"
syn match   vslNumber       "\<0[oO]\o[0-7_]*[uU]\?\>"
syn match   vslFloat        "\<\d\+\.\d\+\%([eE][+-]\?\d\+\)\?[fF]\?\>"
syn match   vslFloat        "\<\d\+\.\%([eE][+-]\?\d\+\)[fF]\?\>"
syn match   vslFloat        "\<\d\+\.\ze[^0-9A-Za-z_.]"
syn match   vslFloat        "\%(\w\)\@<!\.\d\+\%([eE][+-]\?\d\+\)\?[fF]\?\>"
syn match   vslFloat        "\<\d\+[eE][+-]\?\d\+[fF]\?\>"

syn match   vslEscape       contained "\\[nrt0\\'\"]\|\\x\x\x"
syn match   vslBadEscape    contained "\\[^nrt0\\'\"x]"
syn region  vslString       start=+"+ skip=+\\\\\|\\"+ end=+"+ contains=vslEscape,vslBadEscape,@Spell

syn keyword vslTodo         contained TODO FIXME XXX NOTE
syn region  vslComment      start="//" end="$" contains=vslTodo,@Spell
syn region  vslComment      start="/\*" end="\*/" contains=vslTodo,@Spell

hi def link vslConditional  Conditional
hi def link vslRepeat       Repeat
hi def link vslStatement    Statement
hi def link vslKeyword      Keyword
hi def link vslStorage      StorageClass
hi def link vslAttribute    PreProc
hi def link vslType         Type
hi def link vslBoolean      Boolean
hi def link vslBuiltinVar   Special
hi def link vslBuiltin      Function
hi def link vslFunction     Function
hi def link vslFuncDecl     Function
hi def link vslSwizzle      Special
hi def link vslOperator     Operator
hi def link vslNumber       Number
hi def link vslFloat        Float
hi def link vslString       String
hi def link vslEscape       SpecialChar
hi def link vslBadEscape    Error
hi def link vslTodo         Todo
hi def link vslComment      Comment

let b:current_syntax = "vsl"

let &cpo = s:cpo_save
unlet s:cpo_save
