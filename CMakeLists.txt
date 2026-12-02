cmake_minimum_required(VERSION 3.20)
project(mini-os CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(MSVC)
  add_compile_options(/W4 /permissive- /EHsc /utf-8)
else()
  add_compile_options(-Wall -Wextra)
endif()

# kernel + userland sources (everything except the OS entry point)
file(GLOB CORE_SRC CONFIGURE_DEPENDS src/*.cpp)
list(FILTER CORE_SRC EXCLUDE REGEX "src/main\\.cpp$")

# ---- main OS executable ----
add_executable(mini-os src/main.cpp ${CORE_SRC})
target_include_directories(mini-os PRIVATE src)

# ---- test executable ----
file(GLOB TEST_SRC CONFIGURE_DEPENDS tests/*.cpp)
add_executable(mini-os-tests ${TEST_SRC} ${CORE_SRC})
target_include_directories(mini-os-tests PRIVATE src tests)

if(WIN32)
  foreach(t mini-os mini-os-tests)
    target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
  endforeach()
endif()
