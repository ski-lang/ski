" Vim syntax file for Ski.
" Language: Ski
" Maintainer: Ski contributors

if exists('b:current_syntax')
  finish
endif

syntax case match

" Strings and characters ----------------------------------------------------
syntax region skiString start=+"+ skip=+\\\\\|\\"+ end=+"+
      \ contains=skiEscape,@Spell
syntax region skiChar start=+'+ skip=+\\\\\|\\'+ end=+'+
      \ contains=skiEscape

syntax match skiEscape '\\[ntr\\"''0]' contained
syntax match skiEscape '\\u[0-9A-Fa-f]\{4}' contained
syntax match skiEscape '\\u{[0-9A-Fa-f]\{1,6}}' contained

" Numbers -------------------------------------------------------------------
" Integers first, floats second: a later match wins at the same position.
syntax match skiNumber '\<0[xX][0-9A-Fa-f_]\+\>'
syntax match skiNumber '\<0[bB][01_]\+\>'
syntax match skiNumber '\<0[oO][0-7_]\+\>'
syntax match skiNumber '\<\d[0-9_]*\>'
syntax match skiFloat '\<\d[0-9_]*\.\([0-9_]*\)\([eE][+-]\?[0-9_]\+\)\?'
syntax match skiFloat '\<\d[0-9_]*[eE][+-]\?[0-9_]\+\>'
syntax match skiFloat '\<\.[0-9][0-9_]*\([eE][+-]\?[0-9_]\+\)\?'

" Generic declarations and calls -------------------------------------------
" These are defined before keywords and builtins so that a later keyword or
" builtin match wins when both start at the same position.
syntax match skiFunctionDef '\<func\s\+\zs\h\w*'
syntax match skiTypeDef '\<\(struct\|enum\|proto\|impl\|package\|extern\)\s\+\zs\h\w*'
syntax match skiMacroDef '\<\%(postfix\s\+\)\?macro\s\+\zs\h\w*'
syntax keyword skiDeclaration postfix
syntax match skiStructInit '\<\u\w*\ze\s*{'
syntax match skiFunction '\<\h\w*\ze\s*('
syntax match skiMethod '\.\h\w*\ze\s*('

" std.<module>.<function> ----------------------------------------------------
syntax match skiStdNamespace '\<std\ze\.'
syntax match skiStdModule '\<std\.\h\w*\>'
syntax match skiStdMember '\<std\.\h\w*\.\h\w*\>'

" Decorators and enum access -------------------------------------------------
syntax match skiDecorator '@\h\w*'
syntax match skiEnumMember '\<\u\w*\ze\.'
syntax match skiEnumVariant '\.\zs\u\w*'

" Keywords ------------------------------------------------------------------
" `on` / `error`, `as` / `ref` / `weak` / `is` / `in`, `and` / `or` / `not`,
" and `launch` / `wait` / `await` are contextual keywords, highlighted here for
" readability only; they remain usable as identifiers outside their keyword slots.
syntax keyword skiKeyword let const func yield defer launch await wait macro
syntax keyword skiKeyword in is as and or not
syntax keyword skiConditional if else switch case default match
syntax keyword skiRepeat while do for
syntax keyword skiStatement return break continue goto fail on error recover pass
syntax keyword skiDeclaration package import include export extern
syntax keyword skiDeclaration struct impl proto enum
syntax keyword skiBoolean true false
syntax keyword skiNull null
syntax keyword skiSelf self

" Labels are a statement-start `name:` form; this is a line-start heuristic.
syntax match skiLabel '^\s*\h\w*\ze\s*:'

" Types ---------------------------------------------------------------------
syntax keyword skiType any int float number bool string char byte bytes
syntax keyword skiType list dict deque heap set function builtin callable
syntax keyword skiType userdata result error task generator socket listener
syntax keyword skiType websocket stream pair tuple union ref weak tensor file

" Builtins ------------------------------------------------------------------
syntax keyword skiBuiltin print println input str int float bool byte char list dict

" Placeholders ---------------------------------------------------------------
syntax match skiPlaceholder '\$[1-9]\|\$'

" Operators ------------------------------------------------------------------
syntax match skiOperator '|>\|>>>=\|>>>\|>>=\|<<=\|\*\*=\|\*\*\|==\|!=\|<>\|<=\|>=\|&&\|||\|++\|--\|+=\|-=\|\*=\|/=\|%=\|&=\||=\|\^=\|->\|=>\|\.\.\.\=\|?\.\|??\|##'
syntax match skiOperator '[+\-*/%&|^~!<>=]'

" Comments -------------------------------------------------------------------
" Defined last so `//` wins over the division operator at the same position.
syntax match skiComment '//.*$' contains=@Spell

" Highlight links ------------------------------------------------------------
highlight def link skiComment Comment
highlight def link skiString String
highlight def link skiChar Character
highlight def link skiEscape SpecialChar
highlight def link skiFloat Float
highlight def link skiNumber Number
highlight def link skiKeyword Keyword
highlight def link skiConditional Conditional
highlight def link skiRepeat Repeat
highlight def link skiStatement Statement
highlight def link skiDeclaration StorageClass
highlight def link skiBoolean Boolean
highlight def link skiNull Constant
highlight def link skiSelf Identifier
highlight def link skiType Type
highlight def link skiBuiltin Function
highlight def link skiPlaceholder Special
highlight def link skiStdMember Function
highlight def link skiStdNamespace Identifier
highlight def link skiStdModule Identifier
highlight def link skiTypeDef Structure
highlight def link skiFunctionDef Function
highlight def link skiMacroDef Function
highlight def link skiStructInit Type
highlight def link skiFunction Function
highlight def link skiMethod Function
highlight def link skiDecorator PreProc
highlight def link skiEnumMember Type
highlight def link skiEnumVariant Constant
highlight def link skiLabel Label
highlight def link skiOperator Operator

let b:current_syntax = 'ski'
