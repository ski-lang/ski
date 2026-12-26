if(NOT DEFINED INPUT OR NOT DEFINED OUTPUT OR NOT DEFINED SYMBOL)
  message(FATAL_ERROR "embed_asset.cmake requires INPUT, OUTPUT and SYMBOL")
endif()

if(NOT EXISTS "${INPUT}")
  message(FATAL_ERROR "embedded asset not found: ${INPUT}")
endif()

file(READ "${INPUT}" CONTENT)
file(WRITE "${OUTPUT}"
  "/* Generated from ${INPUT}. Do not edit. */\n"
  "static const char ${SYMBOL}[] = R\"SKI_ASSET(${CONTENT})SKI_ASSET\";\n")
