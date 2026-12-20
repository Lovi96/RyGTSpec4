# FEAT-RT-145: libSceJpegDec, the JPEG decoder GT7 decodes its car photos with.
#
# This folder is picked up by the glob in core/libs/CMakeLists.txt. The decoder library
# `decoder_jpeg` is created by add_jpeg_decoder(), which libSceJpegEnc calls and which cannot
# be called twice (it adds core/Decoder/Jpeg). The glob reaches this folder before that one,
# so the target is only linked here and created there.

add_library(libSceJpegDec SHARED EXCLUDE_FROM_ALL ${CMAKE_CURRENT_SOURCE_DIR}/Export.cpp)
target_include_directories(libSceJpegDec PRIVATE ${LIBS_INCLUDE_DIR})
set_target_properties(libSceJpegDec PROPERTIES CXX_EXTENSIONS OFF)
configure_windows_unwind(libSceJpegDec)
target_link_libraries(libSceJpegDec PRIVATE decoder_jpeg)
