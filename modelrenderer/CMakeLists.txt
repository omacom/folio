# Draws 3D models for the preview window, with F3D's library. A program of its
# own: F3D brings some 200 libraries (VTK, Open CASCADE) that nothing else in
# Folio should wait for or need installed, and one of them, jemalloc, can't be
# loaded into a program that's already running.
add_executable(folio-model-renderer main.cpp)
target_include_directories(folio-model-renderer PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(folio-model-renderer PRIVATE Qt6::Core f3d::libf3d)
set_target_properties(folio-model-renderer PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
install(TARGETS folio-model-renderer RUNTIME DESTINATION ${CMAKE_INSTALL_LIBDIR}/folio)
