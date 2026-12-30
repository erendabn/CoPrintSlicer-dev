get_filename_component(_TEST_NAME ${CMAKE_CURRENT_LIST_DIR} NAME)
add_executable(${_TEST_NAME}_tests
  ${_TEST_NAME}_tests.cpp
  test_geometry.cpp
  test_nfp.cpp
  test_nfp_placer.cpp
  printer_parts.cpp
  printer_parts.hpp
  libnest2d_test_utils.hpp
)

target_link_libraries(${_TEST_NAME}_tests test_common libnest2d Catch2::Catch2WithMain)
set_property(TARGET ${_TEST_NAME}_tests PROPERTY FOLDER "tests")

if (WIN32)
	if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug")
		coprintslicer_copy_dlls(COPY_DLLS "Debug" "d" output_dlls_Debug)
	elseif("${CMAKE_BUILD_TYPE}" STREQUAL "RelWithDebInfo")
		coprintslicer_copy_dlls(COPY_DLLS "RelWithDebInfo" "" output_dlls_Release)
	else()
		coprintslicer_copy_dlls(COPY_DLLS "Release" "" output_dlls_Release)
	endif()
endif()

orcaslicer_prepare_xcode_test_target(${_TEST_NAME}_tests)
catch_discover_tests(${_TEST_NAME}_tests)
