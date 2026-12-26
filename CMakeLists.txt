
get_filename_component(dir ${CMAKE_CURRENT_LIST_FILE} PATH)
FILE(GLOB_RECURSE app_sources ${dir}/src/*.cpp)

idf_component_register(SRCS ${app_sources}      
                    REQUIRES "ESP32-audioI2S"
                    INCLUDE_DIRS "src"
                    REQUIRES wear_levelling Arduino
)

# Link-time optimisation for this component, off by default (idf.py -DAUDIOI2S_LTO=ON build)
option(AUDIOI2S_LTO "Compile ESP32-audioI2S with link-time optimisation" OFF)
if(AUDIOI2S_LTO)
    target_compile_options(${COMPONENT_LIB} PRIVATE -flto=auto -ffat-lto-objects)
    # the MP3 decoder gets slower with it
    set_source_files_properties(${dir}/src/mp3_decoder/mp3_decoder.cpp PROPERTIES COMPILE_OPTIONS "-fno-lto")
    # ESP-IDF links with -fno-lto, and the linker then never loads the LTO plugin
    idf_build_get_property(audioi2s_link_options LINK_OPTIONS)
    list(REMOVE_ITEM audioi2s_link_options "-fno-lto")
    idf_build_set_property(LINK_OPTIONS "${audioi2s_link_options}")
    idf_build_set_property(LINK_OPTIONS "-flto=auto" APPEND)
endif()
