# Opt-in browser endpoint. No SDL, filesystem assets or software video codec.
add_executable(web-client web.c transport.c)
target_sources(web-client PRIVATE
  devices.c audio.c camera.c clipboard.c
  ../../server/shadow/X11/x11_clipboard_formats.c)
set_target_properties(web-client PROPERTIES OUTPUT_NAME freerdp SUFFIX ".js")
set_property(TARGET web-client APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/clock.js")
target_link_libraries(web-client PRIVATE freerdp-client freerdp winpr)
target_link_options(web-client PRIVATE
  -Oz -flto -pthread -msimd128 --no-entry -Wl,--gc-sections
  "--js-library=${CMAKE_CURRENT_SOURCE_DIR}/clock.js"
  -sMODULARIZE=1 -sEXPORT_NAME=createFreeRDP -sENVIRONMENT=web,worker
  -sINCOMING_MODULE_JS_API=wasmBinary,onRuntimeInitialized,noExitRuntime,instantiateWasm,onAbort,locateFile,print,printErr,mainScriptUrlOrBlob
  -sPTHREAD_POOL_SIZE=9 -sSTACK_SIZE=1048576 -sDEFAULT_PTHREAD_STACK_SIZE=2097152
  -sINITIAL_MEMORY=67108864 -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=1073741824
  -sEXPORTED_RUNTIME_METHODS=ccall,HEAPU8 -sEXPORTED_FUNCTIONS=_malloc,_free
  -sASSERTIONS=0 -sMALLOC=emmalloc)

# Pull just the Progressive codec from the same LTO archives as the full client.
add_executable(web-tiles tiles.c)
set_target_properties(web-tiles PROPERTIES OUTPUT_NAME tiles SUFFIX ".js")
target_link_libraries(web-tiles PRIVATE freerdp winpr)
target_link_options(web-tiles PRIVATE
  -Oz -flto -pthread -msimd128 --no-entry -Wl,--gc-sections
  -sMODULARIZE=1 -sEXPORT_NAME=createTiles -sENVIRONMENT=web,worker
  -sPTHREAD_POOL_SIZE=0 -sSTACK_SIZE=1048576 -sINITIAL_MEMORY=16777216
  -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=536870912
  -sEXPORTED_RUNTIME_METHODS=HEAPU8 -sEXPORTED_FUNCTIONS=_malloc,_free
  -sASSERTIONS=0 -sMALLOC=emmalloc)
