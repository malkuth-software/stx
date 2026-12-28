# Opt-in measurement executables; external reference sources remain outside Git.
add_executable(stx_bench decode.cpp)
target_link_libraries(stx_bench PRIVATE stx_vorbis)
stx_warnings(stx_bench)
set(STX_BENCH_STB_SOURCE "" CACHE FILEPATH "Pinned external stb_vorbis.c, benchmark only")
if(STX_BENCH_STB_SOURCE)
  add_executable(stx_bench_stb decode.cpp ${STX_BENCH_STB_SOURCE})
  target_compile_features(stx_bench_stb PRIVATE cxx_std_20)
  target_compile_definitions(stx_bench_stb PRIVATE STX_BENCH_STB)
  target_include_directories(stx_bench_stb PRIVATE ../include)
endif()

if(STX_VORBIS_TESTS)
  add_test(NAME stx_vorbis_benchmark_smoke COMMAND stx_bench
    ${CMAKE_CURRENT_SOURCE_DIR}/../tests/corpus/floor1-residue2.ogg 2 1 scalar)
endif()
