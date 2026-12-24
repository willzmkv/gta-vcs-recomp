# The global menu's kit (menu.h): the launcher's draw list, fonts, icons and widgets, compiled a second time for the game.
# The launcher and the game both have namespaces render, ui, platform, core...: here the kit's are renamed, so the two
# never meet at link time and the launcher's sources stay as they are.
set(VCS_KIT "${CMAKE_SOURCE_DIR}/launcher")
set(VCS_KIT_SOURCES
    brief_page.cpp
    kit.cpp
    language.cpp
    look.cpp
    map_page.cpp
    map_picture.cpp
    screen.cpp
    "${VCS_KIT}/core/png.cpp"
    "${VCS_KIT}/render/draw.cpp"
    "${VCS_KIT}/render/font.cpp"
    "${VCS_KIT}/render/icons.cpp"
    "${VCS_KIT}/ui/ui.cpp"
    "${VCS_KIT}/ui/widgets.cpp"
)
if(WIN32)
    list(APPEND VCS_KIT_SOURCES "${VCS_KIT}/render/font_dwrite.cpp")
else()
    list(APPEND VCS_KIT_SOURCES "${VCS_KIT}/render/font_freetype.cpp")
endif()
add_library(vcs_menu STATIC ${VCS_KIT_SOURCES})
target_include_directories(vcs_menu PRIVATE "${VCS_KIT}" "${CMAKE_SOURCE_DIR}/src")
target_compile_definitions(vcs_menu PRIVATE render=vcskit_render ui=vcskit_ui platform=vcskit_platform core=vcskit_core
                           theme=vcskit_theme sound=vcskit_sound i18n=vcskit_i18n STB_IMAGE_STATIC)
if(WIN32)
    target_link_libraries(vcs_menu PRIVATE dwrite)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(VCS_KIT_FONTS REQUIRED IMPORTED_TARGET freetype2 fontconfig)
    target_link_libraries(vcs_menu PRIVATE PkgConfig::VCS_KIT_FONTS)
endif()
