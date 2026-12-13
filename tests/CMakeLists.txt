# Студент 4: тестовий клієнт T7
add_executable(test_client test_client.cpp)

if(WIN32)
  target_link_libraries(test_client PRIVATE ws2_32)
endif()
