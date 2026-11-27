cmake_minimum_required(VERSION 3.22)
project(hxast_v2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)

# TLS for talking to the Claude API. Without OpenSSL the bot only works against an http:// endpoint.
if(APPLE AND EXISTS /opt/homebrew/opt/openssl@3 AND NOT OPENSSL_ROOT_DIR)
  set(OPENSSL_ROOT_DIR /opt/homebrew/opt/openssl@3)
endif()
find_package(OpenSSL)

# ---------------------------------------------------------------------------
# tree-sitter runtime and grammars, fetched as shallow, pinned copies.
# SOURCE_SUBDIR points at a folder that does not exist so CMake only downloads
# the sources; we compile the few files we need ourselves.
# ---------------------------------------------------------------------------
set(TS_TAG     v0.27.0)
set(PY_TAG     v0.25.0)
set(CPP_TAG    v0.23.4)
set(JS_TAG     v0.25.0)
set(TSX_TAG    v0.23.2)   # tree-sitter-typescript: holds both the TypeScript and the TSX grammar
set(JAVA_TAG   v0.23.5)
set(GO_TAG     v0.25.0)

include(FetchContent)
FetchContent_Declare(tree_sitter
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter.git
  GIT_TAG ${TS_TAG} GIT_SHALLOW TRUE SOURCE_SUBDIR _none)
FetchContent_Declare(ts_python
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-python.git
  GIT_TAG ${PY_TAG} GIT_SHALLOW TRUE SOURCE_SUBDIR _none)
FetchContent_Declare(ts_cpp
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-cpp.git
  GIT_TAG ${CPP_TAG} GIT_SHALLOW TRUE SOURCE_SUBDIR _none)
FetchContent_Declare(ts_javascript
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-javascript.git
  GIT_TAG ${JS_TAG} GIT_SHALLOW TRUE SOURCE_SUBDIR _none)
FetchContent_Declare(ts_typescript
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-typescript.git
  GIT_TAG ${TSX_TAG} GIT_SHALLOW TRUE SOURCE_SUBDIR _none)
FetchContent_Declare(ts_java
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-java.git
  GIT_TAG ${JAVA_TAG} GIT_SHALLOW TRUE SOURCE_SUBDIR _none)
FetchContent_Declare(ts_go
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-go.git
  GIT_TAG ${GO_TAG} GIT_SHALLOW TRUE SOURCE_SUBDIR _none)
FetchContent_MakeAvailable(tree_sitter ts_python ts_cpp ts_javascript ts_typescript ts_java ts_go)

# The runtime builds from a single translation unit.
add_library(ts_runtime STATIC ${tree_sitter_SOURCE_DIR}/lib/src/lib.c)
target_include_directories(ts_runtime
  PUBLIC  ${tree_sitter_SOURCE_DIR}/lib/include
  PRIVATE ${tree_sitter_SOURCE_DIR}/lib/src)
target_compile_options(ts_runtime PRIVATE -w)

# Each grammar is parser.c plus an optional scanner.c.
function(add_ts_grammar name dir)
  set(srcs ${dir}/src/parser.c)
  if(EXISTS ${dir}/src/scanner.c)
    list(APPEND srcs ${dir}/src/scanner.c)
  endif()
  add_library(ts_${name} STATIC ${srcs})
  target_include_directories(ts_${name} PRIVATE ${dir}/src)
  target_compile_options(ts_${name} PRIVATE -w)
endfunction()
add_ts_grammar(python     ${ts_python_SOURCE_DIR})
add_ts_grammar(cpp        ${ts_cpp_SOURCE_DIR})
add_ts_grammar(javascript ${ts_javascript_SOURCE_DIR})
add_ts_grammar(typescript ${ts_typescript_SOURCE_DIR}/typescript)
add_ts_grammar(tsx        ${ts_typescript_SOURCE_DIR}/tsx)
add_ts_grammar(java       ${ts_java_SOURCE_DIR})
add_ts_grammar(go         ${ts_go_SOURCE_DIR})

# Stored syntax trees are compressed (they are 10-20 times the size of the code as JSON).
find_package(ZLIB REQUIRED)

# ---------------------------------------------------------------------------
# The Helios DAG engine (the parent project): its scheduler (3-colour DFS cycle removal + priority Kahn) and
# its thread pool run the per-commit indexing DAG.
# ---------------------------------------------------------------------------
set(HELIOS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
add_library(helios_core STATIC ${HELIOS_DIR}/src/scheduler.cpp ${HELIOS_DIR}/src/thread_pool.cpp ${HELIOS_DIR}/src/metrics.cpp)
target_include_directories(helios_core PUBLIC ${HELIOS_DIR}/include)
target_compile_options(helios_core PRIVATE -w)

# ---------------------------------------------------------------------------
# The web UI is one HTML file, compiled into the binary as a string.
# ---------------------------------------------------------------------------
set(UI_FILE ${CMAKE_CURRENT_SOURCE_DIR}/ui/index.html)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${UI_FILE})
file(READ ${UI_FILE} HXUI_HTML)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/ui_html.cpp
  "#include \"ui_html.hpp\"\nnamespace hx {\nconst char* const kUiHtml = R\"HXUI(${HXUI_HTML})HXUI\";\n}\n")

# ---------------------------------------------------------------------------
# hxast
# ---------------------------------------------------------------------------
add_executable(hxast
  src/main.cpp src/git.cpp src/store.cpp src/ast.cpp src/symbols.cpp src/indexer.cpp src/hooks.cpp
  src/repo_service.cpp src/resolve.cpp src/history.cpp src/context.cpp src/mcp.cpp src/http_json.cpp src/anthropic.cpp src/llm.cpp src/claude_session.cpp
  src/gemini_session.cpp src/bot.cpp src/server.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/ui_html.cpp)
target_include_directories(hxast PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../include)   # vendored nlohmann/json and cpp-httplib from Helios
target_link_libraries(hxast PRIVATE ts_runtime ts_python ts_cpp ts_javascript ts_typescript ts_tsx ts_java ts_go
                      helios_core ZLIB::ZLIB Threads::Threads)
target_compile_options(hxast PRIVATE -Wall -Wextra)
# Changing any of these invalidates stored ASTs (the store checks this string).
target_compile_definitions(hxast PRIVATE
  HXAST_PIPELINE_ID="hxast-v2/schema-5/ts-${TS_TAG}/py-${PY_TAG}/cpp-${CPP_TAG}/js-${JS_TAG}/tsx-${TSX_TAG}/java-${JAVA_TAG}/go-${GO_TAG}")
if(OpenSSL_FOUND)
  target_compile_definitions(hxast PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)
  target_link_libraries(hxast PRIVATE OpenSSL::SSL OpenSSL::Crypto)
else()
  message(WARNING "OpenSSL not found: the bot will only work against an http:// ANTHROPIC_BASE_URL")
endif()

# A stand-in for the Claude and Gemini APIs, used by the tests (no key, no network).
add_executable(mock_llm tests/mock_llm.cpp)
target_include_directories(mock_llm PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(mock_llm PRIVATE Threads::Threads)

enable_testing()
add_test(NAME e2e
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.sh $<TARGET_FILE:hxast>)
add_test(NAME links
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/links.sh $<TARGET_FILE:hxast>)
add_test(NAME server
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/server.sh $<TARGET_FILE:hxast> $<TARGET_FILE:mock_llm>)
add_test(NAME mcp
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/mcp.sh $<TARGET_FILE:hxast>)

# ---------------------------------------------------------------------------
# Optional: the unmodified Helios master and worker (need ZeroMQ and cppzmq), so 'hxast plan-helios' can be
# run on a cluster and tested here. Skipped quietly when ZeroMQ is not installed.
# ---------------------------------------------------------------------------
find_path(ZMQ_HPP_DIR zmq.hpp)
find_library(ZMQ_LIBRARY zmq)
if(ZMQ_HPP_DIR AND ZMQ_LIBRARY)
  add_executable(master_node ${HELIOS_DIR}/src/main.cpp ${HELIOS_DIR}/src/parser.cpp ${HELIOS_DIR}/src/scheduler.cpp
                             ${HELIOS_DIR}/src/tracer.cpp)
  add_executable(worker_node ${HELIOS_DIR}/src/worker.cpp)
  foreach(t master_node worker_node)
    target_include_directories(${t} PRIVATE ${HELIOS_DIR}/include ${ZMQ_HPP_DIR})
    target_link_libraries(${t} PRIVATE ${ZMQ_LIBRARY} Threads::Threads)
    target_compile_options(${t} PRIVATE -w)
  endforeach()
  add_test(NAME cluster
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/cluster.sh $<TARGET_FILE:hxast> $<TARGET_FILE:master_node>
            $<TARGET_FILE:worker_node>)
  set_tests_properties(cluster PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)   # Helios uses fixed ports 5555-5558, 8080
else()
  message(STATUS "ZeroMQ not found: the Helios master/worker and the cluster test are not built")
endif()
