cmake_minimum_required(VERSION 3.24)
project(stx_installed_consumer LANGUAGES CXX)
enable_testing()
find_package(stx_vorbis CONFIG REQUIRED)
add_executable(installed_streaming ../streaming.cpp)
target_link_libraries(installed_streaming PRIVATE stx_vorbis::stx_vorbis)
add_test(NAME installed_streaming COMMAND installed_streaming
  ${CMAKE_CURRENT_SOURCE_DIR}/../corpus/floor0-residue0.ogg
  ${CMAKE_CURRENT_SOURCE_DIR}/../corpus/floor1-residue2.ogg)
# stx_vorbis's dependency reaches the consumer through the package alone:
# find_package(stx_vorbis) finds STXlib (stx_vorbisConfig), and the consumer
# uses stxlib::fft through stx_vorbis's link interface, one STXlib for both.
add_executable(installed_coexist coexist.cpp)
target_link_libraries(installed_coexist PRIVATE stx_vorbis::stx_vorbis)
add_test(NAME installed_coexist COMMAND installed_coexist
  ${CMAKE_CURRENT_SOURCE_DIR}/../corpus/floor1-residue2.ogg)
