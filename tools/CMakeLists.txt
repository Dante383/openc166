if(NOT OPENC166_ISAGEN_EXECUTABLE)
    add_executable(isagen isagen.cpp)
    target_include_directories(isagen PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(isagen PRIVATE openc166_options)
endif()

# The simulator's instruction throughput (tools/simbench.cpp).
option(OPENC166_BUILD_SIMBENCH "Build simbench, the simulator throughput benchmark" ${OPENC166_TOP_LEVEL})
if(OPENC166_BUILD_SIMBENCH)
    add_executable(simbench simbench.cpp)
    target_link_libraries(simbench PRIVATE openc166_core openc166_options)
endif()
