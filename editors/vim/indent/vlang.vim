" Vim indent file for vLang: braces work as in C.
if exists("b:did_indent")
  finish
endif
let b:did_indent = 1

setlocal cindent
" No indent for case labels in select, none after a declaration's return type
setlocal cinoptions=:0,l1,g0,t0,(s,j1,J1
setlocal cinkeys-=0#

let b:undo_indent = "setlocal cin< cino< cink<"
