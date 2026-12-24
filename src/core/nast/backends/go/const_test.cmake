# 自分へ戻る定数を参照する定数を、nast2go が出さないこと (example/feature_test/recurse_defs.bgn)。
# `x ::= y` で y が自分へ戻る定数なら、x だけ出すと Go で y が未定義になる。
# 使い方: cmake -DNAST2GO=<nast2go> -DINPUT=<recurse_defs.bgn> -P const_test.cmake
execute_process(COMMAND "${NAST2GO}" -i "${INPUT}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "nast2go failed (${rc}): ${err}")
endif()
foreach(e "skipped constant x: refers to skipped constant y" "skipped constant y: refers to itself" "skipped constant z: refers to itself")
    if(NOT err MATCHES "${e}")
        message(FATAL_ERROR "missing: ${e}\n${err}")
    endif()
endforeach()
if(out MATCHES "const x")
    message(FATAL_ERROR "x was emitted:\n${out}")
endif()
