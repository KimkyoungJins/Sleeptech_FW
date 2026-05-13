# Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
# file LICENSE.rst or https://cmake.org/licensing for details.

cmake_minimum_required(VERSION ${CMAKE_VERSION}) # this file comes with cmake

# If CMAKE_DISABLE_SOURCE_CHANGES is set to true and the source directory is an
# existing directory in our source tree, calling file(MAKE_DIRECTORY) on it
# would cause a fatal error, even though it would be a no-op.
if(NOT EXISTS "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog")
  file(MAKE_DIRECTORY "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog")
endif()
file(MAKE_DIRECTORY
  "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog/build/nrf_eog"
  "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog/build/_sysbuild/sysbuild/images/nrf_eog-prefix"
  "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog/build/_sysbuild/sysbuild/images/nrf_eog-prefix/tmp"
  "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog/build/_sysbuild/sysbuild/images/nrf_eog-prefix/src/nrf_eog-stamp"
  "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog/build/_sysbuild/sysbuild/images/nrf_eog-prefix/src"
  "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog/build/_sysbuild/sysbuild/images/nrf_eog-prefix/src/nrf_eog-stamp"
)

set(configSubDirs )
foreach(subDir IN LISTS configSubDirs)
    file(MAKE_DIRECTORY "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog/build/_sysbuild/sysbuild/images/nrf_eog-prefix/src/nrf_eog-stamp/${subDir}")
endforeach()
if(cfgdir)
  file(MAKE_DIRECTORY "/Users/kim_kyoungkun/Desktop/Embeded/Capston2/nrf_eog/build/_sysbuild/sysbuild/images/nrf_eog-prefix/src/nrf_eog-stamp${cfgdir}") # cfgdir has leading slash
endif()
