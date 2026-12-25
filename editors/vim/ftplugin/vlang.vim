" Vim filetype plugin for vLang
if exists("b:did_ftplugin")
  finish
endif
let b:did_ftplugin = 1

setlocal expandtab shiftwidth=4 softtabstop=4 tabstop=4
setlocal commentstring=//\ %s
setlocal comments=s1:/*,mb:*,ex:*/,://
setlocal formatoptions-=t formatoptions+=croql
setlocal suffixesadd=.vl
setlocal include=^\\s*import\\s\\+
setlocal includeexpr=substitute(substitute(v:fname,';$','',''),'\\.','/','g')

let b:undo_ftplugin = "setlocal et< sw< sts< ts< cms< com< fo< sua< inc< inex<"
