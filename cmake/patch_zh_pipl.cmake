if(NOT DEFINED FILE)
  message(FATAL_ERROR "FILE must be specified")
endif()

file(READ "${FILE}" content)
string(REGEX REPLACE "#define[ \t]+(RSCL32|LC|RSCS32)[^\r\n]*\r?\n" "" content "${content}")
string(FIND "${content}" "XXXX AI" pos)
if(pos EQUAL -1)
  message(FATAL_ERROR "Expected 7-byte menu placeholder 'XXXX AI' not found in ${FILE}")
endif()
# Exact GBK (CP936) bytes for "痕迹 AI": BA DB BC A3 20 41 49.
string(REPLACE "XXXX AI" "\\272\\333\\274\\243 AI" content "${content}")
file(WRITE "${FILE}" "${content}")
