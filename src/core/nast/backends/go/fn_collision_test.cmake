# 同じ名前の fn が 2 つのモジュールにあるとき、nast2go がその名前の fn を断ること
# (testdata/fn_collision.bgn)。Go では 1 つの名前になるので、黙ってどちらかを呼ぶと誤る。
# 使い方: cmake -DNAST2GO=<nast2go> -DINPUT=<fn_collision.bgn> -P fn_collision_test.cmake
execute_process(COMMAND "${NAST2GO}" -i "${INPUT}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "nast2go failed (${rc}): ${err}")
endif()
foreach(f UsesLocal UsesImported)
    if(NOT err MATCHES "skipped ${f}: calls fn pick, which was skipped: fn pick is declared in more than one module")
        message(FATAL_ERROR "${f} was not refused for the name collision:\n${err}")
    endif()
endforeach()
if(out MATCHES "func pick")
    message(FATAL_ERROR "pick was emitted")
endif()
