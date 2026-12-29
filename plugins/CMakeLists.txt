# plugins are shared objects that sphaira loads by itself, see
# sphaira/source/plugin.cpp. the ones of the Switch 1 build work on both consoles,
# what differs between them is in sphaira.

set(PLUGIN_DIR ${CMAKE_CURRENT_SOURCE_DIR})

# stands in for sphaira when a plugin is linked, so that a function which is
# missing from host_symbols.inc is an error here and not on the console.
add_library(plugin_host_objects OBJECT host_stub.c)
target_include_directories(plugin_host_objects PRIVATE ${PLUGIN_DIR})
target_compile_options(plugin_host_objects PRIVATE -fno-builtin -fPIC -w)
set_target_properties(plugin_host_objects PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)

set(PLUGIN_HOST ${CMAKE_CURRENT_BINARY_DIR}/libsphaira.so)
add_custom_command(
    OUTPUT ${PLUGIN_HOST}
    COMMAND ${CMAKE_C_COMPILER} -shared -nostdlib -Wl,-soname,sphaira $<TARGET_OBJECTS:plugin_host_objects> -o ${PLUGIN_HOST}
    DEPENDS plugin_host_objects $<TARGET_OBJECTS:plugin_host_objects>
    COMMAND_EXPAND_LISTS
    VERBATIM
)

add_custom_target(plugin_host DEPENDS ${PLUGIN_HOST})

# add_plugin(<name> OUTPUT <file> SOURCES <sources> LIBRARIES <static libraries>)
function(add_plugin name)
    cmake_parse_arguments(PARSE_ARGV 1 PLUGIN "" "OUTPUT" "SOURCES;LIBRARIES")

    add_library(${name}_objects OBJECT ${PLUGIN_SOURCES})
    target_include_directories(${name}_objects PRIVATE ${PLUGIN_DIR})
    target_compile_options(${name}_objects PRIVATE
        -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
        -fPIC -fno-math-errno -fvisibility=hidden -ffunction-sections -fdata-sections
        # plugins do not link the c++ runtime.
        $<$<COMPILE_LANGUAGE:CXX>:-fno-threadsafe-statics>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-use-cxa-atexit>
    )
    set_target_properties(${name}_objects PROPERTIES
        INTERPROCEDURAL_OPTIMIZATION OFF
        C_STANDARD 17
        CXX_STANDARD 23
        CXX_EXTENSIONS ON
    )

    set(elf ${CMAKE_CURRENT_BINARY_DIR}/${name}.so)
    add_custom_command(
        OUTPUT ${PLUGIN_OUTPUT}
        COMMAND ${CMAKE_C_COMPILER} -shared -nostdlib -s
            -Wl,--gc-sections -Wl,-Bsymbolic -Wl,--no-undefined -Wl,--hash-style=sysv
            -Wl,-z,max-page-size=0x1000 -Wl,-z,separate-code
            -Wl,--version-script=${PLUGIN_DIR}/plugin.map
            $<TARGET_OBJECTS:${name}_objects>
            -Wl,--start-group ${PLUGIN_LIBRARIES} -Wl,--end-group -lgcc
            ${PLUGIN_HOST}
            -o ${elf}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${elf} -DOUTPUT=${PLUGIN_OUTPUT} -P ${PLUGIN_DIR}/compress.cmake
        DEPENDS ${name}_objects $<TARGET_OBJECTS:${name}_objects> plugin_host
            ${PLUGIN_DIR}/host_symbols.inc ${PLUGIN_DIR}/plugin.map ${PLUGIN_DIR}/compress.cmake
        COMMAND_EXPAND_LISTS
        VERBATIM
    )
    add_custom_target(${name} ALL DEPENDS ${PLUGIN_OUTPUT})
endfunction()

add_subdirectory(video)
