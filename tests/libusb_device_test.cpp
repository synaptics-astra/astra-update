// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Synaptics Incorporated

#include "libusb_device.hpp"
#include "test_support.hpp"

namespace {

struct KernelDriverState
{
    int capability = 1;
    int active = 0;
    int detachResult = LIBUSB_SUCCESS;
    int claimResult = LIBUSB_SUCCESS;
    int retryClaimResult = LIBUSB_SUCCESS;
    int queries = 0;
    int detaches = 0;
    int claims = 0;
    int queriedInterface = -1;
    int detachedInterface = -1;
    int claimedInterface = -1;
    bool configurationMissing = false;
    int configurationFailures = 0;
    int configurations = 0;
    int reopenResult = LIBUSB_SUCCESS;
    int reopens = 0;
    int closes = 0;
    int resets = 0;
} state;

libusb_config_descriptor configuration{};

struct InterfaceClaimed {};

class TestDevice : public LibUSBDevice
{
public:
    TestDevice() : LibUSBDevice(nullptr, "test", nullptr, nullptr)
    {
        m_interfaceNumber = 3;
    }
};

int Open(TestDevice &device)
{
    return device.Open([](USBDevice::USBEvent, uint8_t *, size_t) {});
}

void RequireInterfaceClaim()
{
    TestDevice device;
    REQUIRE_THROWS(InterfaceClaimed, Open(device));
}

}

extern "C" {

int LIBUSB_CALL libusb_has_capability(uint32_t capability)
{
    REQUIRE(capability == LIBUSB_CAP_SUPPORTS_DETACH_KERNEL_DRIVER);
    return state.capability;
}

int LIBUSB_CALL libusb_kernel_driver_active(libusb_device_handle *, int interfaceNumber)
{
    REQUIRE(state.claims == 1);
    ++state.queries;
    state.queriedInterface = interfaceNumber;
    return state.active;
}

int LIBUSB_CALL libusb_detach_kernel_driver(libusb_device_handle *, int interfaceNumber)
{
    REQUIRE(state.claims == 1 && state.queries == 1);
    ++state.detaches;
    state.detachedInterface = interfaceNumber;
    return state.detachResult;
}

libusb_device * LIBUSB_CALL libusb_get_device(libusb_device_handle *)
{
    return nullptr;
}

int LIBUSB_CALL libusb_get_active_config_descriptor(libusb_device *, libusb_config_descriptor **config)
{
    if (state.configurationMissing) {
        *config = nullptr;
        return LIBUSB_ERROR_NOT_FOUND;
    }
    configuration.bNumInterfaces = 1;
    *config = &configuration;
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_get_config_descriptor(libusb_device *, uint8_t index,
    libusb_config_descriptor **config)
{
    REQUIRE(index == 0);
    configuration.bNumInterfaces = 1;
    configuration.bConfigurationValue = 1;
    *config = &configuration;
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_set_configuration(libusb_device_handle *, int config)
{
    REQUIRE(config == 1);
    ++state.configurations;
    return state.configurations <= state.configurationFailures
        ? LIBUSB_ERROR_NO_DEVICE : LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_open(libusb_device *, libusb_device_handle **handle)
{
    REQUIRE(state.closes == state.reopens + 1);
    REQUIRE(*handle == nullptr);
    ++state.reopens;
    *handle = nullptr;
    return state.reopenResult;
}

void LIBUSB_CALL libusb_close(libusb_device_handle *)
{
    ++state.closes;
}

int LIBUSB_CALL libusb_reset_device(libusb_device_handle *)
{
    ++state.resets;
    return LIBUSB_ERROR_NO_DEVICE;
}

void LIBUSB_CALL libusb_free_config_descriptor(libusb_config_descriptor *config)
{
    REQUIRE(config == &configuration);
}

int LIBUSB_CALL libusb_get_device_descriptor(libusb_device *, libusb_device_descriptor *descriptor)
{
    *descriptor = {};
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_get_device_speed(libusb_device *)
{
    return LIBUSB_SPEED_HIGH;
}

int LIBUSB_CALL libusb_claim_interface(libusb_device_handle *, int interfaceNumber)
{
    ++state.claims;
    state.claimedInterface = interfaceNumber;
    const int result = state.claims == 1 ? state.claimResult : state.retryClaimResult;
    if (result == LIBUSB_SUCCESS) {
        // Stop before endpoint/transfer setup; no test accesses USB hardware.
        throw InterfaceClaimed{};
    }
    return result;
}

}

int main(int argc, char **argv)
{
    test::Suite suite;
    suite.Add("closed-device-cannot-be-reopened", [] {
        state = {};
        TestDevice device;
        device.Close();
        REQUIRE(Open(device) == -1);
        REQUIRE(state.claims == 0 && state.configurations == 0 && state.reopens == 0);
    });
#ifdef PLATFORM_MACOS
    suite.Add("configuration-contention-reopens-before-retrying", [] {
        state = {};
        state.configurationMissing = true;
        state.configurationFailures = 1;
        RequireInterfaceClaim();
        REQUIRE(state.configurations == 2);
        REQUIRE(state.closes == 1 && state.reopens == 1);
        REQUIRE(state.resets == 0 && state.detaches == 0);
    });
    suite.Add("configuration-contention-can-survive-more-than-one-reopen", [] {
        state = {};
        state.configurationMissing = true;
        state.configurationFailures = 2;
        RequireInterfaceClaim();
        REQUIRE(state.configurations == 3);
        REQUIRE(state.closes == 2 && state.reopens == 2);
        REQUIRE(state.resets == 0);
    });
    suite.Add("persistent-configuration-contention-is-bounded-without-reset", [] {
        state = {};
        state.configurationMissing = true;
        state.configurationFailures = 100;
        TestDevice device;
        REQUIRE(Open(device) == -1);
        REQUIRE(state.configurations == 4 && state.reopens == 3);
        REQUIRE(state.closes == state.reopens);
        REQUIRE(state.claims == 0 && state.resets == 0 && state.detaches == 0);
    });
    suite.Add("failed-reopen-aborts-without-reset-or-claim", [] {
        for (const int error : {LIBUSB_ERROR_NO_DEVICE, LIBUSB_ERROR_ACCESS}) {
            state = {};
            state.configurationMissing = true;
            state.configurationFailures = 1;
            state.reopenResult = error;
            TestDevice device;
            REQUIRE(Open(device) == -1);
            REQUIRE(state.configurations == 1 && state.reopens == 1 && state.closes == 1);
            REQUIRE(state.claims == 0 && state.resets == 0);
        }
    });
#endif
    suite.Add("claimable-interface-needs-no-detach-permission-even-with-reported-driver", [] {
        state = {};
        state.active = 1;
        state.detachResult = LIBUSB_ERROR_ACCESS;
        RequireInterfaceClaim();
        REQUIRE(state.claims == 1 && state.claimedInterface == 3);
        REQUIRE(state.queries == 0 && state.detaches == 0);
    });
    suite.Add("busy-interface-driver-is-detached-from-selected-interface-before-retry", [] {
        state = {};
        state.claimResult = LIBUSB_ERROR_BUSY;
        state.active = 1;
        RequireInterfaceClaim();
        REQUIRE(state.claims == 2 && state.claimedInterface == 3);
        REQUIRE(state.queries == 1 && state.queriedInterface == 3);
        REQUIRE(state.detaches == 1 && state.detachedInterface == 3);
    });
    suite.Add("busy-interface-without-driver-is-not-detached", [] {
        state = {};
        state.claimResult = LIBUSB_ERROR_BUSY;
        TestDevice device;
        REQUIRE(Open(device) == -1);
        REQUIRE(state.claims == 1 && state.queries == 1 && state.detaches == 0);
    });
    suite.Add("non-busy-claim-errors-abort-without-query-or-detach", [] {
        for (const int error : {LIBUSB_ERROR_ACCESS, LIBUSB_ERROR_NO_DEVICE}) {
            state = {};
            state.claimResult = error;
            TestDevice device;
            REQUIRE(Open(device) == -1);
            REQUIRE(state.claims == 1 && state.queries == 0 && state.detaches == 0);
        }
    });
    suite.Add("detach-errors-still-abort-open", [] {
        for (const int error : {LIBUSB_ERROR_ACCESS, LIBUSB_ERROR_NO_DEVICE}) {
            state = {};
            state.claimResult = LIBUSB_ERROR_BUSY;
            state.active = 1;
            state.detachResult = error;
            TestDevice device;
            REQUIRE(Open(device) == -1);
            REQUIRE(state.claims == 1 && state.detaches == 1);
        }
    });
    suite.Add("driver-disappearing-or-transitioning-during-detach-is-tolerated", [] {
        for (const int error : {LIBUSB_ERROR_NOT_FOUND, LIBUSB_ERROR_INVALID_PARAM}) {
            state = {};
            state.claimResult = LIBUSB_ERROR_BUSY;
            state.active = 1;
            state.detachResult = error;
            RequireInterfaceClaim();
            REQUIRE(state.claims == 2 && state.detaches == 1);
        }
    });
    suite.Add("driver-query-errors-abort-without-detaching", [] {
        for (const int error : {LIBUSB_ERROR_ACCESS, LIBUSB_ERROR_NO_DEVICE,
            LIBUSB_ERROR_NOT_SUPPORTED, LIBUSB_ERROR_INVALID_PARAM}) {
            state = {};
            state.claimResult = LIBUSB_ERROR_BUSY;
            state.active = error;
            TestDevice device;
            REQUIRE(Open(device) == -1);
            REQUIRE(state.queries == 1 && state.detaches == 0);
        }
    });
    suite.Add("failed-claim-after-detach-still-aborts", [] {
        for (const int error : {LIBUSB_ERROR_BUSY, LIBUSB_ERROR_ACCESS}) {
            state = {};
            state.claimResult = LIBUSB_ERROR_BUSY;
            state.retryClaimResult = error;
            state.active = 1;
            TestDevice device;
            REQUIRE(Open(device) == -1);
            REQUIRE(state.claims == 2 && state.detaches == 1);
        }
    });
    suite.Add("unsupported-detach-skips-query-and-detach", [] {
        state = {};
        state.claimResult = LIBUSB_ERROR_BUSY;
        state.capability = 0;
        TestDevice device;
        REQUIRE(Open(device) == -1);
        REQUIRE(state.queries == 0 && state.detaches == 0);
    });
    return suite.Run(argc, argv);
}
