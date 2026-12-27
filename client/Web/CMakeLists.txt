# Opt-in browser endpoint. No SDL, filesystem assets or software video codec.
add_executable(web-client web.c transport.c)
set_target_properties(web-client PROPERTIES OUTPUT_NAME freerdp SUFFIX ".js")
target_link_libraries(web-client PRIVATE freerdp-client freerdp winpr)
target_link_options(web-client PRIVATE
  -Oz -flto -pthread -msimd128 --no-entry -Wl,--gc-sections
  -sMODULARIZE=1 -sEXPORT_NAME=createFreeRDP -sENVIRONMENT=web,worker
  -sPTHREAD_POOL_SIZE=4 -sSTACK_SIZE=1048576 -sDEFAULT_PTHREAD_STACK_SIZE=2097152
  -sINITIAL_MEMORY=67108864 -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=1073741824
  -sEXPORTED_RUNTIME_METHODS=ccall,HEAPU8 -sEXPORTED_FUNCTIONS=_malloc,_free
  -sASSERTIONS=0 -sMALLOC=emmalloc)
