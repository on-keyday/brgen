# CMAKE_TOOLCHAIN_FILE として読ませ、FetchContent の googletest を取得済みソースに差し替える。
# 版は対象プロジェクトの CMakeLists.txt の URL から読む (brgen と rebrgen で版が違う)。
# googletest を使わないプロジェクトや、手元に無い版では何も設定しない。
if(EXISTS "${CMAKE_SOURCE_DIR}/CMakeLists.txt")
    file(STRINGS "${CMAKE_SOURCE_DIR}/CMakeLists.txt" _gtest_url
        REGEX "googletest/archive/refs/tags/v[0-9.]+\\.zip")
    if(_gtest_url MATCHES "tags/v([0-9.]+)\\.zip")
        set(_gtest_dir "$ENV{GOOGLETEST_ROOT}/googletest-${CMAKE_MATCH_1}")
        if(IS_DIRECTORY "${_gtest_dir}")
            set(FETCHCONTENT_SOURCE_DIR_GOOGLETEST "${_gtest_dir}")
        endif()
        unset(_gtest_dir)
    endif()
    unset(_gtest_url)
endif()
