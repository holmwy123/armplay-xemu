# ArmPlay: xemu as a libretro core. Included at the end of the port's android/app/src/main/cpp/CMakeLists.txt (see apply_patch.py),
# so every target and variable of the port's build is here. Built like the port's own libxemu.so, without its SDL app (xemu_android.cpp).
add_library(xemu_libretro SHARED
  ${CMAKE_CURRENT_LIST_DIR}/xemu_libretro.cpp
  ${CMAKE_CURRENT_LIST_DIR}/armplay_glue.c
  xemu_lan.cpp
  android_crash_handler.cpp
  vmstate_if_android.c
  xemu_fatx_import.c
  block_chd.c
  x1box_chd.c
)
foreach(prop INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS)
  get_target_property(v xemu ${prop})
  if(v)
    set_property(TARGET xemu_libretro PROPERTY ${prop} "${v}")
  endif()
endforeach()
get_target_property(xemu_links xemu LINK_LIBRARIES)
target_link_libraries(xemu_libretro PRIVATE ${xemu_links} mediandk nativewindow)
target_include_directories(xemu_libretro PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_compile_definitions(xemu_libretro PRIVATE ARMPLAY_LIBRETRO)
add_dependencies(xemu_libretro glib_ep)
set_target_properties(xemu_libretro PROPERTIES OUTPUT_NAME "xemu_libretro_android")
target_link_options(xemu_libretro PRIVATE "-Wl,--exclude-libs,ALL" "-Wl,-Bsymbolic")
# xemu's own code with ArmPlay's changes switched on (ui/xemu.c, ui/xemu-input.c, the APU: see apply_patch.py)
target_compile_definitions(xemu_core PRIVATE ARMPLAY_LIBRETRO)
