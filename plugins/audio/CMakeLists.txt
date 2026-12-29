find_package(Qt6 6.2 REQUIRED COMPONENTS Multimedia)

add_library(minecrash_audio MODULE
    audio_engine.cpp
    synthesizer.cpp
    synthesizer.h
)
target_include_directories(minecrash_audio PRIVATE "${PROJECT_SOURCE_DIR}")
target_link_libraries(minecrash_audio PRIVATE Qt6::Multimedia)

set(app_dir "${PROJECT_BINARY_DIR}")
if(CMAKE_CONFIGURATION_TYPES)
    string(APPEND app_dir "/$<CONFIG>")
endif()
if(APPLE)
    set(plugin_output "${app_dir}/minecrash-ext/plugins")
else()
    set(plugin_output "${app_dir}/plugins")
endif()
set_target_properties(minecrash_audio PROPERTIES
    PREFIX ""
    SUFFIX "${CMAKE_SHARED_LIBRARY_SUFFIX}"
    LIBRARY_OUTPUT_DIRECTORY "${plugin_output}"
    RUNTIME_OUTPUT_DIRECTORY "${plugin_output}"
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

install(TARGETS minecrash_audio
    LIBRARY DESTINATION "${ext_plugin_dir}" COMPONENT Ext
    RUNTIME DESTINATION "${ext_plugin_dir}" COMPONENT Ext
)
