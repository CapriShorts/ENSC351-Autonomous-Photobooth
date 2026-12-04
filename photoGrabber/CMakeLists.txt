add_library(grabber STATIC grabber.c)

target_include_directories(grabber PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE "${PROJECT_SOURCE_DIR}/include"
)

target_link_libraries(grabber PUBLIC
    pthread
)