set(ASTRA_UNIT_TEST_TARGETS)
foreach(component IN ITEMS test-support image boot-image-collection boot-image device-api log console utils
    flash-image tag-detection uboot-validation emmc-flash-image spi-flash-image nand-flash-image
    fastboot-device usb-callback-worker usb-transport libusb-device astra-device-impl sl16xx-device sl26xx-device
    astra-device-manager)
    string(REPLACE "-" "_" source_name ${component})
    add_executable(${component}-test ${source_name}_test.cpp)
    target_include_directories(${component}-test PRIVATE ${PROJECT_SOURCE_DIR}/lib)
    target_link_libraries(${component}-test PRIVATE astraupdate)
    if(component STREQUAL "usb-transport" OR component STREQUAL "libusb-device")
        target_include_directories(${component}-test PRIVATE ${CMAKE_BINARY_DIR}/libusb/include)
    endif()
    if(component STREQUAL "libusb-device")
        # Redirect selected libusb calls only in the test's copy of the implementation.
        target_sources(${component}-test PRIVATE ${PROJECT_SOURCE_DIR}/lib/libusb_device.cpp)
        foreach(function IN ITEMS has_capability kernel_driver_active detach_kernel_driver get_device
            get_active_config_descriptor free_config_descriptor get_device_descriptor get_device_speed
            claim_interface get_config_descriptor set_configuration open close reset_device)
            target_compile_definitions(${component}-test PRIVATE
                libusb_${function}=test_libusb_${function})
        endforeach()
    endif()
    if(ASTRA_ENABLE_COVERAGE)
        target_compile_options(${component}-test PRIVATE --coverage -O0 -g)
    endif()
    add_test(NAME ${component} COMMAND ${component}-test)
    if(component MATCHES "^(flash-image|tag-detection|uboot-validation|.*-flash-image)$")
        set_tests_properties(${component} PROPERTIES LABELS "unit;flash" TIMEOUT 30)
    elseif(component MATCHES "^(fastboot-device|usb-callback-worker|usb-transport|libusb-device|astra-device-impl|sl16xx-device|sl26xx-device|astra-device-manager)$")
        set_tests_properties(${component} PROPERTIES LABELS "unit;simulated-device" TIMEOUT 30)
    else()
        set_tests_properties(${component} PROPERTIES LABELS "unit;core" TIMEOUT 30)
    endif()
    list(APPEND ASTRA_UNIT_TEST_TARGETS ${component}-test)
endforeach()
add_custom_target(unit-tests DEPENDS ${ASTRA_UNIT_TEST_TARGETS})
