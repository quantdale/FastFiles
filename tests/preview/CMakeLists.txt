add_executable(ffpreview_tests
  test_preview.cpp
  ../../src/ui/src/Preview.cpp
)
target_include_directories(ffpreview_tests PRIVATE ../../src/ui/src ../../src/protocol/include)
target_link_libraries(ffpreview_tests PRIVATE cldapi windowscodecs ole32)
add_test(NAME ffpreview_tests COMMAND ffpreview_tests)
set_tests_properties(ffpreview_tests PROPERTIES TIMEOUT 120)
