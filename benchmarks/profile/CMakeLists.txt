# Sampling-profiler harness. Compiled with debug info and without the static
# library so that llvm-symbolizer can attribute inlined frames to source lines.
add_executable(bench_profile
	profile_workload.cpp
	${PROJECT_SOURCE_DIR}/src/formatter.cpp
	${PROJECT_SOURCE_DIR}/src/transport.cpp
	${PROJECT_SOURCE_DIR}/src/sink.cpp)

target_include_directories(bench_profile PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_features(bench_profile PRIVATE cxx_std_20)
target_compile_options(bench_profile PRIVATE
	"$<$<CXX_COMPILER_ID:MSVC>:/O2;/Zi>"
	"$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-O2;-g;-DNDEBUG>")
