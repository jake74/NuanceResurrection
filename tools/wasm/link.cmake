# How the WebAssembly build is linked (included from CMakeLists.txt).
#
# main() only starts a thread (tools/wasm/host.cpp): a page's own thread may
# not block, and the core sleeps and waits. Every thread has its own copy of the
# function table, which grows as blocks are compiled. The BIOS files travel
# inside the program; the disc image does not (src/discimage.cpp).
set(NUANCE_WASM_DIR ${CMAKE_CURRENT_LIST_DIR})
target_link_options(nuance_libretro PRIVATE
    -pthread
    -sPTHREAD_POOL_SIZE=12
    -sEXIT_RUNTIME=0
    -sALLOW_TABLE_GROWTH=1
    -sALLOW_MEMORY_GROWTH=1
    -sINITIAL_MEMORY=268435456
    -sMAXIMUM_MEMORY=2147483648
    -sSTACK_SIZE=4194304
    -sDEFAULT_PTHREAD_STACK_SIZE=4194304
    -sENVIRONMENT=node,web,worker
    -sMAX_WEBGL_VERSION=2
    -sMIN_WEBGL_VERSION=2
    -sFULL_ES3=1
    -sOFFSCREENCANVAS_SUPPORT=1
    -sFORCE_FILESYSTEM=1
    -lnodefs.js
    -sEXPORTED_RUNTIME_METHODS=wasmMemory,HEAP32,HEAPU32,HEAP16,FS
    "SHELL:--pre-js ${NUANCE_WASM_DIR}/pre.js"
    "SHELL:--embed-file ${CMAKE_CURRENT_SOURCE_DIR}/bios.cof@/sys/bios.cof"
    "SHELL:--embed-file ${CMAKE_CURRENT_SOURCE_DIR}/minibios.cof@/sys/minibios.cof"
    "SHELL:--embed-file ${CMAKE_CURRENT_SOURCE_DIR}/minibiosX.cof@/sys/minibiosX.cof"
    "SHELL:--embed-file ${CMAKE_CURRENT_SOURCE_DIR}/nuance.cfg@/sys/nuance.cfg"
    -O3
)
set_property(TARGET nuance_libretro APPEND PROPERTY LINK_DEPENDS ${NUANCE_WASM_DIR}/pre.js)
