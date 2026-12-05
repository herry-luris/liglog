function(liglog_add_test name file_name)
    add_executable(${name} ${CMAKE_CURRENT_SOURCE_DIR}/${file_name}.cpp)
    target_link_libraries(${name} PRIVATE liglog)
    add_test(NAME ${name} COMMAND ${name})
    # Every test must terminate on its own; the queue tests wait on condition
    # variables and the sink test spawns a child process.
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endfunction()

liglog_add_test(test_interface interface)
liglog_add_test(test_logger logger)
liglog_add_test(test_formatter formatter)
liglog_add_test(test_sink sink)
liglog_add_test(test_transport transport)
liglog_add_test(test_lig lig)
liglog_add_test(test_mpmc mpmc)
