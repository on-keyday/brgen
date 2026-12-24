# 同じ名前の宣言が 2 つのモジュールにあるとき、nast2go がその名前の宣言を断ること。
# Go では 1 つの名前になるので、黙ってどちらかを使うと誤る。
#   testdata/fn_collision.bgn    fn
#   testdata/type_collision.bgn  format / enum
# 使い方: cmake -DNAST2GO=<nast2go> -DINPUT=<.bgn> -P collision_test.cmake
execute_process(COMMAND "${NAST2GO}" -i "${INPUT}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "nast2go failed (${rc}): ${err}")
endif()
get_filename_component(case "${INPUT}" NAME_WE)
if(case STREQUAL "fn_collision")
    set(expected
        "skipped UsesLocal: calls fn pick, which was skipped: fn pick is declared in more than one module"
        "skipped UsesImported: calls fn pick, which was skipped: fn pick is declared in more than one module")
    set(absent "func pick")
elseif(case STREQUAL "type_collision")
    set(expected
        "skipped Item: Item is declared in more than one module"
        "skipped Kind: Kind is declared in more than one module"
        "skipped UsesLocal: uses skipped Item"
        "skipped UsesImported: uses skipped Item")
    set(absent "type Item ")
else()
    message(FATAL_ERROR "unknown case ${case}")
endif()
foreach(e IN LISTS expected)
    if(NOT err MATCHES "${e}")
        message(FATAL_ERROR "missing: ${e}\n${err}")
    endif()
endforeach()
if(out MATCHES "${absent}")
    message(FATAL_ERROR "emitted: ${absent}")
endif()
