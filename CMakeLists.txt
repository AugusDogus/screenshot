# Matches:
#   Windows: cl /TC screenshot_windows.c /MD /O1 /GL /Gy /DNDEBUG ^
#      /link user32.lib gdi32.lib msimg32.lib shell32.lib ^
#            /SUBSYSTEM:WINDOWS /LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO /DEBUG:NONE
#   macOS: clang screenshot_macos.m -framework Cocoa -framework Carbon -o screenshot

cmake_minimum_required(VERSION 3.25)

if(APPLE)
  project(screenshot C OBJC)
else()
  project(screenshot C)
endif()

if(APPLE)
  # macOS build
  add_executable(screenshot MACOSX_BUNDLE screenshot_macos.m)
  
  target_link_libraries(screenshot PRIVATE
    "-framework Cocoa"
    "-framework Carbon"
    "-framework CoreGraphics"
    "-framework ScreenCaptureKit"
  )
  
  set_target_properties(screenshot PROPERTIES
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.screenshot.app"
    MACOSX_BUNDLE_BUNDLE_NAME "Screenshot"
    MACOSX_BUNDLE_BUNDLE_VERSION "1.0"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "1.0"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/Info.plist"
  )
  
  # Enable ARC
  set_property(TARGET screenshot PROPERTY
    COMPILE_FLAGS "-fobjc-arc")
  
elseif(WIN32)
  # Windows build
  add_executable(screenshot WIN32 screenshot_windows.c)

  if (MSVC)
    set(CMAKE_C_FLAGS_RELEASE    "/TC /O1 /Gy /GL /DNDEBUG" CACHE STRING "" FORCE)
    set(CMAKE_C_FLAGS_MINSIZEREL "/TC /O1 /Gy /GL /DNDEBUG" CACHE STRING "" FORCE)

    set_property(TARGET screenshot PROPERTY
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

    set(CMAKE_EXE_LINKER_FLAGS_RELEASE
        "/SUBSYSTEM:WINDOWS /LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO /DEBUG:NONE"
        CACHE STRING "" FORCE)
    set(CMAKE_EXE_LINKER_FLAGS_MINSIZEREL
        "/SUBSYSTEM:WINDOWS /LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO /DEBUG:NONE"
        CACHE STRING "" FORCE)

    set_property(TARGET screenshot PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  endif()

  target_link_libraries(screenshot PRIVATE user32 gdi32 msimg32 shell32)

elseif(UNIX AND NOT APPLE)
  # A plain Wayland client drawn with cairo: no toolkit, so it starts in
  # about a millisecond.
  find_package(PkgConfig REQUIRED)
  find_package(Threads REQUIRED)
  pkg_check_modules(SHOT_LINUX REQUIRED IMPORTED_TARGET
    wayland-client xkbcommon cairo)
  find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

  # Vendored, since distros don't all ship them (ext-image-copy-capture needs
  # wayland-protocols 1.37, layer-shell comes from wlr-protocols). Some are
  # only here because another protocol refers to one of their interfaces:
  # ext-foreign-toplevel-list (capture sources), xdg-shell (layer-shell
  # popups) and tablet (cursor-shape).
  set(SHOT_PROTOCOLS
    cursor-shape-v1
    ext-foreign-toplevel-list-v1
    ext-image-capture-source-v1
    ext-image-copy-capture-v1
    tablet-v2
    wlr-layer-shell-unstable-v1
    xdg-output-unstable-v1
    xdg-shell)
  set(SHOT_PROTOCOL_SOURCES)
  foreach(name IN LISTS SHOT_PROTOCOLS)
    set(xml ${CMAKE_CURRENT_SOURCE_DIR}/protocols/${name}.xml)
    set(header ${CMAKE_CURRENT_BINARY_DIR}/${name}-client-protocol.h)
    set(code ${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c)
    add_custom_command(OUTPUT ${header}
      COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${header}
      DEPENDS ${xml})
    add_custom_command(OUTPUT ${code}
      COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${code}
      DEPENDS ${xml})
    list(APPEND SHOT_PROTOCOL_SOURCES ${header} ${code})
  endforeach()

  add_executable(screenshot
    screenshot_linux.c
    screenshot_linux_capture.c
    screenshot_linux_marks.c
    screenshot_linux_toolbar.c
    ${SHOT_PROTOCOL_SOURCES})
  target_include_directories(screenshot PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
  target_link_libraries(screenshot PRIVATE
    PkgConfig::SHOT_LINUX Threads::Threads m)
endif()
