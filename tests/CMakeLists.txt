aux_source_directory(. TEST_SRC_LIST)

foreach(TEST_SRC ${TEST_SRC_LIST})
  #生成测试程序名TEST_EXE_NAME
  STRING(REGEX REPLACE "^\./|\.cpp" "" TEST_EXE_NAME ${TEST_SRC})
  message("添加测试程序: ${TEST_EXE_NAME}")
  add_executable(${TEST_EXE_NAME} ${TEST_SRC})

  target_link_libraries(${TEST_EXE_NAME} ${PROJECT_NAME}_static)
  
endforeach(TEST_SRC ${TEST_SRC_LIST})

foreach(scenario timers burst scheduler server hooks events cancellation deadlines fibers)
  add_test(NAME runtime_${scenario} COMMAND test_runtime ${scenario})
  set_tests_properties(runtime_${scenario} PROPERTIES TIMEOUT 10)
endforeach()
