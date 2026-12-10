if(NOT DEFINED KEX_BINARY OR NOT DEFINED KEX_SOURCE_DIR OR
   NOT DEFINED KEX_ARTIFACT_TEST_DIR)
    message(FATAL_ERROR
        "KEX_BINARY, KEX_SOURCE_DIR, and KEX_ARTIFACT_TEST_DIR are required")
endif()

file(REMOVE_RECURSE "${KEX_ARTIFACT_TEST_DIR}")
file(MAKE_DIRECTORY "${KEX_ARTIFACT_TEST_DIR}")
file(COPY "${KEX_SOURCE_DIR}/src/stdlib"
    DESTINATION "${KEX_ARTIFACT_TEST_DIR}")
set(test_source_dir "${KEX_ARTIFACT_TEST_DIR}/stdlib")
set(test_runtime_dir "${KEX_ARTIFACT_TEST_DIR}/runtime")
file(MAKE_DIRECTORY "${test_runtime_dir}")
file(WRITE "${test_runtime_dir}/Kex.Obsolete.beam" "stale")
file(WRITE "${test_runtime_dir}/Kex.Obsolete.core" "stale")

execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env
        "KEX_STDLIB_DIR=${test_source_dir}"
        "${KEX_BINARY}" --build-prelude "${test_runtime_dir}"
    RESULT_VARIABLE build_result
    OUTPUT_VARIABLE build_stdout
    ERROR_VARIABLE build_stderr)
if(NOT build_result EQUAL 0)
    message(FATAL_ERROR
        "isolated prelude build failed (${build_result})\n"
        "stdout:\n${build_stdout}\n"
        "stderr:\n${build_stderr}")
endif()

foreach(extension IN ITEMS beam core)
    if(EXISTS "${test_runtime_dir}/Kex.Obsolete.${extension}")
        message(FATAL_ERROR "stale Kex.Obsolete.${extension} survived prelude build")
    endif()
endforeach()
if(NOT EXISTS "${test_runtime_dir}/kex_prelude.beam")
    message(FATAL_ERROR "prelude entry beam was not produced")
endif()

file(GLOB companion_beams "${test_runtime_dir}/Kex.*.beam")
if(NOT companion_beams)
    message(FATAL_ERROR "prelude companion beams were not produced")
endif()

# Nested stdlib files are compiled into the artifact too, not only the ones
# at the root (kexhq/kex#840).
foreach(nested IN ITEMS Kex.Data.Set Kex.Net.HTTP Kex.Units.SI Kex.Control.Retry)
    if(NOT EXISTS "${test_runtime_dir}/${nested}.beam")
        message(FATAL_ERROR "nested stdlib module ${nested} was not compiled into the artifact")
    endif()
endforeach()

file(WRITE "${KEX_ARTIFACT_TEST_DIR}/check.kex" "main do\n  1\nend\n")
macro(check_against_artifact)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env
            "KEX_STDLIB_DIR=${test_source_dir}"
            "KEX_RUNTIME_DIR=${test_runtime_dir}"
            "${KEX_BINARY}" --check "${KEX_ARTIFACT_TEST_DIR}/check.kex"
        RESULT_VARIABLE check_result
        OUTPUT_VARIABLE check_stdout
        ERROR_VARIABLE check_stderr)
endmacro()

check_against_artifact()
if(check_stderr MATCHES "does not match its sources")
    message(FATAL_ERROR
        "the fresh artifact was rejected as stale\n"
        "stderr:\n${check_stderr}")
endif()

# Every source the artifact is built from is in its digest: a root-level
# prelude file, a nested opt-in file, and the manifest, which sets the
# compilation order. Each is changed, checked, and put back.
foreach(changed IN ITEMS math.kex data/set.kex prelude.kex)
    file(READ "${test_source_dir}/${changed}" original)
    file(APPEND "${test_source_dir}/${changed}"
        "\n# Source-freshness regression: interface intentionally unchanged.\n")
    check_against_artifact()
    file(WRITE "${test_source_dir}/${changed}" "${original}")
    if(check_result EQUAL 0 OR NOT check_stderr MATCHES "does not match its sources")
        message(FATAL_ERROR
            "stale ${changed} was not rejected (${check_result})\n"
            "stdout:\n${check_stdout}\n"
            "stderr:\n${check_stderr}")
    endif()
endforeach()

file(REMOVE_RECURSE "${KEX_ARTIFACT_TEST_DIR}")
