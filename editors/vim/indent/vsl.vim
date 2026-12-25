" Vim indent file for Vitra Shader Language (.vsl): braces work as in C.
if exists("b:did_indent")
  finish
endif
let b:did_indent = 1

setlocal cindent
setlocal cinoptions=:0,l1,g0,t0,(s,j1,J1
setlocal cinkeys-=0#

let b:undo_indent = "setlocal cin< cino< cink<"
