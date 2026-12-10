# The fixture library as a CMake project: an installable target with a
# CMake package configuration and a pkg-config file, for the
# --build-install and --cmake-package tests of cxx_make_module.
cmake_minimum_required(VERSION 3.16)
project(fx VERSION 1.2.3 LANGUAGES CXX)
include(GNUInstallDirs)

add_library(fx fx.cpp)
add_library(fx::fx ALIAS fx)
target_compile_features(fx PUBLIC cxx_std_20)
# Private: must not reach a consumer.
target_compile_definitions(fx PRIVATE FX_BUILDING_ITSELF=1)
target_include_directories(fx PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
set_target_properties(fx PROPERTIES POSITION_INDEPENDENT_CODE ON)

install(TARGETS fx EXPORT fxTargets)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT fxTargets NAMESPACE fx:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/fx)
include(CMakePackageConfigHelpers)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/fxConfig.cmake
     "include(\${CMAKE_CURRENT_LIST_DIR}/fxTargets.cmake)\n")
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/fxConfigVersion.cmake
  COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/fxConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/fxConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/fx)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/fx.pc
"prefix=${CMAKE_INSTALL_PREFIX}
includedir=\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}
libdir=\${prefix}/${CMAKE_INSTALL_LIBDIR}

Name: fx
Description: generator fixture
Version: ${PROJECT_VERSION}
Cflags: -I\${includedir}
Libs: -L\${libdir} -lfx
")
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/fx.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
