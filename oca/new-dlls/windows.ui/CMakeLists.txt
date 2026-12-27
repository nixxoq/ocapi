
add_definitions(-D__WINESRC__)
include_directories(${REACTOS_SOURCE_DIR}/include/reactos/wine)
include_directories(${CMAKE_CURRENT_BINARY_DIR})
spec2def(windows.ui.dll windows.ui.spec)

set(baseaddress_windows.ui     0x64000000)

add_idl_headers(windowsuiidl
    inputpaneinterop.idl
    uiviewsettingsinterop.idl
    weakreference.idl
    winrt_ui.idl)

list(APPEND SOURCE
    accessibilitysettings.c
    inputpane.c
    main.c
    uisettings.c
    uiviewsettings.c
    weakref.c
    version.rc
    # spec2def names its output after the DLL name up to the first dot
    ${CMAKE_CURRENT_BINARY_DIR}/windows_stubs.c
    ${CMAKE_CURRENT_BINARY_DIR}/windows.def)

add_library(windows.ui SHARED ${SOURCE})
set_module_type(windows.ui win32dll)
target_link_libraries(windows.ui wine)
add_importlibs(windows.ui combase advapi32 user32 msvcrt kernel32 ntdll)
add_dependencies(windows.ui windowsuiidl wsdk)
add_cd_file(TARGET windows.ui DESTINATION reactos/system32 FOR all)
