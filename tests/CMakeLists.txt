add_executable(dr-engine-tests engine_tests.cpp)
# SQLite builds a version 1 annotation database to exercise the schema migration.
target_link_libraries(dr-engine-tests PRIVATE dr_engine miniz dr_sqlite)
add_test(NAME engine COMMAND dr-engine-tests)
add_executable(dr-mobi-tests mobi_tests.cpp)
target_link_libraries(dr-mobi-tests PRIVATE dr_engine)
# Kindle fixtures were generated once with calibre's ebook-convert; calibre is not needed here.
target_compile_definitions(dr-mobi-tests PRIVATE DR_KINDLE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/kindle")
add_test(NAME mobi COMMAND dr-mobi-tests)
add_executable(dr-epub ../tools/epub_cli.cpp)
target_link_libraries(dr-epub PRIVATE dr_engine)
add_executable(dr-agent ../tools/agent_cli.cpp ../app/src/agent_runner.cpp)
target_link_libraries(dr-agent PRIVATE dr_engine)
target_compile_definitions(dr-agent PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
set_target_properties(dr-epub dr-engine-tests dr-mobi-tests dr-agent PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# JavaScript navigation tests use Node's built-in runner; no npm dependencies.
find_program(DR_NODE_EXECUTABLE NAMES node)
if(DR_NODE_EXECUTABLE)
  execute_process(COMMAND "${DR_NODE_EXECUTABLE}" --version
    OUTPUT_VARIABLE DR_NODE_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE)
  string(REGEX REPLACE "^v" "" DR_NODE_VERSION "${DR_NODE_VERSION}")
  if(DR_NODE_VERSION VERSION_GREATER_EQUAL "22.7")
    add_test(NAME reader-navigation COMMAND "${DR_NODE_EXECUTABLE}"
      --experimental-strip-types --test "${CMAKE_CURRENT_SOURCE_DIR}/reader_navigation_tests.ts")
    add_test(NAME frontend-state COMMAND "${DR_NODE_EXECUTABLE}"
      --experimental-strip-types --test "${CMAKE_CURRENT_SOURCE_DIR}/frontend_state_tests.ts")
    add_test(NAME agent-chat COMMAND "${DR_NODE_EXECUTABLE}"
      --experimental-strip-types --test "${CMAKE_CURRENT_SOURCE_DIR}/agent_tests.ts")
  endif()
endif()
