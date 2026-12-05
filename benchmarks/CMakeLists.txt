function(liglog_add_benchmark name)
	add_executable(${name} ${CMAKE_CURRENT_SOURCE_DIR}/${name}.cpp)
	target_link_libraries(${name} PRIVATE liglog)
	target_compile_options(${name} PRIVATE
								$<$<CXX_COMPILER_ID:MSVC>:/O2>
								$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-O2>)
	target_compile_definitions(${name} PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:NDEBUG>)
endfunction()

liglog_add_benchmark(bench_liglog)

# ---------------------------------------------------------------------------
# spdlog comparison benchmark.
#
# Two ways to provide spdlog, in order of preference:
#   1. LIGLOG_SPDLOG_INCLUDE_DIR points at an include directory containing
#      spdlog/spdlog.h. spdlog and fmt are then compiled header-only
#      (SPDLOG_HEADER_ONLY + FMT_HEADER_ONLY). This is what makes the
#      comparison possible with MinGW against a vcpkg tree built by MSVC.
#   2. An installed CMake package (find_package(spdlog CONFIG)).
#
# Configure with, for example:
#   -DLIGLOG_SPDLOG_INCLUDE_DIR=D:/vcpkg/installed/x64-windows/include
# ---------------------------------------------------------------------------
set(LIGLOG_SPDLOG_INCLUDE_DIR "" CACHE PATH
	"include directory of a spdlog source/install tree (header-only bench_spdlog)")
set(LIGLOG_HAVE_SPDLOG OFF)

if(LIGLOG_SPDLOG_INCLUDE_DIR)
	if(EXISTS "${LIGLOG_SPDLOG_INCLUDE_DIR}/spdlog/spdlog.h")
		add_executable(bench_spdlog ${CMAKE_CURRENT_SOURCE_DIR}/bench_spdlog.cpp)
		target_include_directories(bench_spdlog PRIVATE ${LIGLOG_SPDLOG_INCLUDE_DIR})
		# spdlog defines SPDLOG_HEADER_ONLY itself when SPDLOG_COMPILED_LIB is
		# absent; only fmt needs to be told to be header-only.
		target_compile_definitions(bench_spdlog PRIVATE FMT_HEADER_ONLY)
		target_compile_features(bench_spdlog PRIVATE cxx_std_20)
		set(LIGLOG_HAVE_SPDLOG ON)
	else()
		message(WARNING
			"LIGLOG_SPDLOG_INCLUDE_DIR does not contain spdlog/spdlog.h; "
			"bench_spdlog will not be built")
	endif()
else()
	find_package(spdlog CONFIG QUIET)
	if(TARGET spdlog::spdlog)
		add_executable(bench_spdlog ${CMAKE_CURRENT_SOURCE_DIR}/bench_spdlog.cpp)
		target_link_libraries(bench_spdlog PRIVATE spdlog::spdlog)
		target_compile_features(bench_spdlog PRIVATE cxx_std_20)
		set(LIGLOG_HAVE_SPDLOG ON)
	endif()
endif()

if(LIGLOG_HAVE_SPDLOG)
	message(STATUS "liglog: building bench_spdlog (spdlog comparison)")
	target_compile_options(bench_spdlog PRIVATE
								$<$<CXX_COMPILER_ID:MSVC>:/O2>
								$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-O2>)
	target_compile_definitions(bench_spdlog PRIVATE
								$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:NDEBUG>)
else()
	message(STATUS "liglog: spdlog not found, bench_spdlog will not be built")
endif()

# CPU sampling profiler harness (see benchmarks/profile/README.md).
option(LIGLOG_BUILD_PROFILE "build the liglog sampling profiler harness" OFF)
if(LIGLOG_BUILD_PROFILE)
	add_subdirectory(profile)
endif()
