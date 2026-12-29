# the decoders of the video player, with devkitPro's libraries:
#   (dkp-)pacman -S switch-ffmpeg switch-libass
set(libraries)
foreach (name avformat avcodec swresample swscale avutil dav1d ass harfbuzz freetype fribidi png bz2 z)
    find_library(plugin_${name}_lib ${name})
    if (NOT plugin_${name}_lib)
        message(FATAL_ERROR "lib${name} is not installed, run '(dkp-)pacman -S switch-ffmpeg switch-libass' or configure with -DENABLE_VIDEO=OFF")
    endif()
    list(APPEND libraries ${plugin_${name}_lib})
endforeach()

find_path(plugin_ffmpeg_inc libavcodec/avcodec.h REQUIRED)
find_path(plugin_freetype_inc ft2build.h PATH_SUFFIXES freetype2 REQUIRED)

add_plugin(sphaira_video
    OUTPUT ${CMAKE_BINARY_DIR}/sphaira_video.plugin
    SOURCES
        source/codecs.c
        source/engine.cpp
        source/input.cpp
        source/player.cpp
        source/player_video.cpp
        source/plugin.cpp
        source/subtitles.cpp
        source/thumbnail.cpp
    LIBRARIES ${libraries}
)
target_include_directories(sphaira_video_objects PRIVATE include ${plugin_ffmpeg_inc} ${plugin_freetype_inc})
