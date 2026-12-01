// SPDX-License-Identifier: Apache-2.0
// Copyright 2025 Synaptics Incorporated

#include <iostream>
#include <cstddef>
#include <iomanip>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>

#include "libusb_device.hpp"
#include "astra_log.hpp"

LibUSBDevice::~LibUSBDevice()
{
    ASTRA_LOG;

    Close();
}

int LibUSBDevice::Open(std::function<void(USBEvent event, uint8_t *buf, size_t size)> usbEventCallback)
{
    ASTRA_LOG;

    std::lock_guard<std::mutex> lock(m_closeMutex);
    if (m_shutdown.load()) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Cannot open a USB device after it has been closed" << endLog;
        return -1;
    }

    int ret = 0;

    if (m_config) {
        // Already open; update the event callback so a re-open (e.g. after ProbeSerial)
        // installs the caller's handler without going through full open again.
        if (usbEventCallback) {
            m_usbEventCallback = usbEventCallback;
        }
        log(ASTRA_LOG_LEVEL_INFO) << "USB device is already open" << endLog;
        return 0;
    }

    if (!usbEventCallback) {
        return 1;
    }

    m_usbEventCallback = usbEventCallback;

    // Get config descriptor with retry logic - device may be in transitional state
    const int maxRetries = 4;
    const int retryDelayMs = 100;
    bool configValid = false;
#ifdef PLATFORM_MACOS
    bool retryDeviceOpen = false;
#endif

    for (int attempt = 0; attempt < maxRetries; ++attempt) {
#ifdef PLATFORM_MACOS
        if (retryDeviceOpen) {
            retryDeviceOpen = false;
            log(ASTRA_LOG_LEVEL_INFO) << "Reopening USB device to retry exclusive configuration access" << endLog;
            libusb_close(m_handle);
            m_handle = nullptr;
            ret = libusb_open(m_device, &m_handle);
            if (ret < 0) {
                log(ASTRA_LOG_LEVEL_ERROR) << "Failed to reopen USB device: "
                    << libusb_error_name(ret) << endLog;
                return -1;
            }
        }
#endif
        if (m_config) {
            libusb_free_config_descriptor(m_config);
            m_config = nullptr;
        }

        libusb_device *device = libusb_get_device(m_handle);
        ret = libusb_get_active_config_descriptor(device, &m_config);
        if (ret == LIBUSB_ERROR_NOT_FOUND) {
            // macOS may report no active configuration even when one is available.
            // Select the first configuration before claiming the interface.
            libusb_config_descriptor *firstConfig = nullptr;
            const int descriptorRet = libusb_get_config_descriptor(device, 0, &firstConfig);
            if (descriptorRet == LIBUSB_SUCCESS && firstConfig != nullptr) {
                log(ASTRA_LOG_LEVEL_INFO) << "No active USB configuration; selecting configuration "
                    << static_cast<int>(firstConfig->bConfigurationValue) << endLog;
                ret = libusb_set_configuration(m_handle, firstConfig->bConfigurationValue);
                if (ret == LIBUSB_SUCCESS) {
                    m_config = firstConfig;
                } else {
                    log(ASTRA_LOG_LEVEL_WARNING) << "Failed to select USB configuration: "
                        << libusb_error_name(ret) << endLog;
                    libusb_free_config_descriptor(firstConfig);
#ifdef PLATFORM_MACOS
                    // Darwin permits non-exclusive opens, but SetConfiguration then
                    // reports NotOpen as NO_DEVICE. A fresh open can regain access.
                    retryDeviceOpen = ret == LIBUSB_ERROR_NO_DEVICE;
#endif
                }
            } else {
                log(ASTRA_LOG_LEVEL_WARNING) << "No active USB configuration and failed to read configuration 0: "
                    << libusb_error_name(descriptorRet) << endLog;
                if (firstConfig != nullptr) {
                    libusb_free_config_descriptor(firstConfig);
                }
                ret = descriptorRet;
            }
        }
        if (ret < 0) {
            log(ASTRA_LOG_LEVEL_WARNING) << "Failed to get config descriptor (attempt "
                << (attempt + 1) << "/" << maxRetries << "): " << libusb_error_name(ret) << endLog;
        } else if (m_config->bNumInterfaces == 0) {
            log(ASTRA_LOG_LEVEL_WARNING) << "Config descriptor has 0 interfaces (attempt "
                << (attempt + 1) << "/" << maxRetries << ")" << endLog;
        } else {
            configValid = true;
            break;
        }

        if (attempt < maxRetries - 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(retryDelayMs));
        }
    }

    // If retries failed, reset the device to unstick it and return error
    // The reset will trigger re-enumeration and the transport will create a new device instance
    if (!configValid) {
#ifdef PLATFORM_MACOS
        if (retryDeviceOpen) {
            log(ASTRA_LOG_LEVEL_ERROR) << "USB configuration unavailable after " << maxRetries
                << " attempts; another application may hold exclusive device access" << endLog;
            return -1;
        }
#endif
        log(ASTRA_LOG_LEVEL_WARNING) << "Config descriptor invalid after " << maxRetries
            << " attempts, resetting device" << endLog;

        int resetRet = libusb_reset_device(m_handle);
        if (resetRet < 0) {
            log(ASTRA_LOG_LEVEL_ERROR) << "Device reset failed: " << libusb_error_name(resetRet) << endLog;
        } else {
            log(ASTRA_LOG_LEVEL_INFO) << "Device reset successful, waiting for re-enumeration" << endLog;
        }

        return -1;
    }

    log(ASTRA_LOG_LEVEL_INFO) << "Configuration Descriptor:" << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bLength: " << static_cast<int>(m_config->bLength) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bDescriptorType: " << static_cast<int>(m_config->bDescriptorType) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  wTotalLength: " << m_config->wTotalLength << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bNumInterfaces: " << static_cast<int>(m_config->bNumInterfaces) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bConfigurationValue: " << static_cast<int>(m_config->bConfigurationValue) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  iConfiguration: " << static_cast<int>(m_config->iConfiguration) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bmAttributes: " << static_cast<int>(m_config->bmAttributes) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  MaxPower: " << static_cast<int>(m_config->MaxPower) << endLog;

    unsigned char serialNumber[256];
    libusb_device_descriptor desc;
    ret = libusb_get_device_descriptor(m_device, &desc);
    if (ret < 0) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Failed to get device descriptor: " << libusb_error_name(ret) << endLog;
        return -1;
    }

    if (desc.iSerialNumber != 0) {
        ret = libusb_get_string_descriptor_ascii(m_handle, desc.iSerialNumber, serialNumber, sizeof(serialNumber));
        if (ret < 0) {
            log(ASTRA_LOG_LEVEL_ERROR) << "Failed to get serial number: " << libusb_error_name(ret) << endLog;
        } else {
            m_serialNumber = std::string(serialNumber, serialNumber + ret);
            log(ASTRA_LOG_LEVEL_INFO) << "Serial number: " << m_serialNumber << endLog;
        }
    }

    log(ASTRA_LOG_LEVEL_DEBUG) << "USB Path: " << m_usbPath << endLog;

    // Log the negotiated USB link speed.  For fastboot bulk transfers High Speed
    // (480 Mb/s) is expected; Full Speed (12 Mb/s) limits throughput to ~1 MB/s.
    // Speed is negotiated in hardware during the USB 2.0 HS chirp sequence and
    // cannot be changed by host software after enumeration.  If Full Speed is
    // reported when connected directly to a macOS USB4/Thunderbolt port but High
    // Speed works on Linux/Windows (and works on macOS through a USB 2.0 HS hub),
    // the root cause is that Apple's USB4 USB2-compatibility tunnel adds latency
    // to the chirp-response path that exceeds the tolerance in the SL261x DWC2
    // controller.  Fix: adjust GUSBCFG.USBTRDTIM and confirm DCFG.DEVSPD in the
    // SL261x U-Boot USB driver.  See docs/sl261x-uboot-hs-chirp-fix.md.
    {
        const int speed = libusb_get_device_speed(m_device);
        static const char *kSpeedNames[] = {
            "Unknown", "Low (1.5 Mb/s)", "Full (12 Mb/s)",
            "High (480 Mb/s)", "SuperSpeed (5 Gb/s)", "SuperSpeed+ (10 Gb/s)"
        };
        const int kSpeedNamesCount = static_cast<int>(sizeof(kSpeedNames) / sizeof(kSpeedNames[0]));
        const char *speedName = (speed >= 0 && speed < kSpeedNamesCount) ? kSpeedNames[speed] : "Unknown";
        log(ASTRA_LOG_LEVEL_INFO) << "USB device speed: " << speedName << endLog;

        if (speed == LIBUSB_SPEED_FULL) {
            log(ASTRA_LOG_LEVEL_WARNING)
                << "USB device at " << m_usbPath << " is at Full Speed (12 Mb/s); "
                << "expected High Speed (480 Mb/s). "
                << "Hardware workaround: connect through a dedicated USB 2.0 High Speed hub."
                << endLog;
        }
    }

    ret = libusb_claim_interface(m_handle, m_interfaceNumber);
    // A reported driver need not prevent access; avoid privileged detachment
    // unless claiming the interface actually fails because it is busy.
    if (ret == LIBUSB_ERROR_BUSY &&
        libusb_has_capability(LIBUSB_CAP_SUPPORTS_DETACH_KERNEL_DRIVER)) {
        log(ASTRA_LOG_LEVEL_DEBUG) << "Interface " << m_interfaceNumber
            << " is busy; checking whether kernel-driver detachment is required" << endLog;
        const int driverActive = libusb_kernel_driver_active(m_handle, m_interfaceNumber);
        if (driverActive < 0) {
            log(ASTRA_LOG_LEVEL_ERROR) << "Failed to query kernel driver: "
                << libusb_error_name(driverActive) << endLog;
            return -1;
        }
        if (driverActive == 1) {
            const int detachRet = libusb_detach_kernel_driver(m_handle, m_interfaceNumber);
            if (detachRet < 0 && detachRet != LIBUSB_ERROR_NOT_FOUND &&
                detachRet != LIBUSB_ERROR_INVALID_PARAM) {
                log(ASTRA_LOG_LEVEL_ERROR) << "Failed to detach kernel driver: "
                    << libusb_error_name(detachRet) << endLog;
                return -1;
            }
            ret = libusb_claim_interface(m_handle, m_interfaceNumber);
        }
    }
    if (ret < 0) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Failed to claim interface: " << libusb_error_name(ret) << endLog;
        return -1;
    }

    // Find the claimed interface descriptor (use alternate setting 0)
    const libusb_interface_descriptor *ifaceDesc = nullptr;
    for (int i = 0; i < m_config->bNumInterfaces; ++i) {
        const libusb_interface &interface = m_config->interface[i];
        for (int j = 0; j < interface.num_altsetting; ++j) {
            const libusb_interface_descriptor &altsetting = interface.altsetting[j];
            if (altsetting.bInterfaceNumber == m_interfaceNumber && altsetting.bAlternateSetting == 0) {
                ifaceDesc = &altsetting;
                break;
            }
        }
        if (ifaceDesc) break;
    }

    if (!ifaceDesc) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Interface " << m_interfaceNumber << " not found in config descriptor" << endLog;
        return -1;
    }

    log(ASTRA_LOG_LEVEL_INFO) << "Interface Descriptor:" << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bLength: " << static_cast<int>(ifaceDesc->bLength) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bDescriptorType: " << static_cast<int>(ifaceDesc->bDescriptorType) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bInterfaceNumber: " << static_cast<int>(ifaceDesc->bInterfaceNumber) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bAlternateSetting: " << static_cast<int>(ifaceDesc->bAlternateSetting) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bNumEndpoints: " << static_cast<int>(ifaceDesc->bNumEndpoints) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bInterfaceClass: " << static_cast<int>(ifaceDesc->bInterfaceClass) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bInterfaceSubClass: " << static_cast<int>(ifaceDesc->bInterfaceSubClass) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  bInterfaceProtocol: " << static_cast<int>(ifaceDesc->bInterfaceProtocol) << endLog;
    log(ASTRA_LOG_LEVEL_INFO) << "  iInterface: " << static_cast<int>(ifaceDesc->iInterface) << endLog;

    // Discover endpoints from the claimed interface
    for (int k = 0; k < ifaceDesc->bNumEndpoints; ++k) {
        const libusb_endpoint_descriptor &endpoint = ifaceDesc->endpoint[k];
        log(ASTRA_LOG_LEVEL_INFO) << "Endpoint Descriptor:" << endLog;
        log(ASTRA_LOG_LEVEL_INFO) << "  bLength: " << static_cast<int>(endpoint.bLength) << endLog;
        log(ASTRA_LOG_LEVEL_INFO) << "  bDescriptorType: " << static_cast<int>(endpoint.bDescriptorType) << endLog;
        log(ASTRA_LOG_LEVEL_INFO) << "  bEndpointAddress: " << static_cast<int>(endpoint.bEndpointAddress) << endLog;
        log(ASTRA_LOG_LEVEL_INFO) << "  bmAttributes: " << static_cast<int>(endpoint.bmAttributes) << endLog;
        log(ASTRA_LOG_LEVEL_INFO) << "  wMaxPacketSize: " << endpoint.wMaxPacketSize << endLog;
        log(ASTRA_LOG_LEVEL_INFO) << "  bInterval: " << static_cast<int>(endpoint.bInterval) << endLog;

        uint8_t transferType = endpoint.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK;
        bool isIn = (endpoint.bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN;

        if (isIn) {
            if (transferType == LIBUSB_TRANSFER_TYPE_INTERRUPT) {
                m_interruptInSize = endpoint.wMaxPacketSize;
                m_interruptInEndpoint = endpoint.bEndpointAddress;
            } else if (transferType == LIBUSB_TRANSFER_TYPE_BULK) {
                m_bulkInSize = endpoint.wMaxPacketSize;
                m_bulkInEndpoint = endpoint.bEndpointAddress;
            }
        } else {
            if (transferType == LIBUSB_TRANSFER_TYPE_INTERRUPT) {
                m_interruptOutSize = endpoint.wMaxPacketSize;
                m_interruptOutEndpoint = endpoint.bEndpointAddress;
            } else if (transferType == LIBUSB_TRANSFER_TYPE_BULK) {
                m_bulkOutSize = endpoint.wMaxPacketSize;
                m_bulkOutEndpoint = endpoint.bEndpointAddress;
            }
        }

        // Clear any halt condition on the endpoint
        ret = libusb_clear_halt(m_handle, endpoint.bEndpointAddress);
        if (ret < 0 && ret != LIBUSB_ERROR_NOT_FOUND) {
            log(ASTRA_LOG_LEVEL_ERROR) << "Failed to clear halt on endpoint 0x"
                << std::hex << static_cast<int>(endpoint.bEndpointAddress) << std::dec
                << ": " << libusb_error_name(ret) << endLog;
            return -1;
        }
    }

    // Validate that required endpoints were found
    if (m_interruptInEndpoint == 0 || m_interruptInSize == 0) {
        log(ASTRA_LOG_LEVEL_DEBUG) << "Interrupt IN endpoint not found (bulk-only mode)" << endLog;
    }
    if (m_interruptOutEndpoint == 0 || m_interruptOutSize == 0) {
        log(ASTRA_LOG_LEVEL_DEBUG) << "Interrupt OUT endpoint not found (bulk-only mode)" << endLog;
    }
    if (m_bulkOutEndpoint == 0 || m_bulkOutSize == 0) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Bulk OUT endpoint not found" << endLog;
        return -1;
    }

    log(ASTRA_LOG_LEVEL_DEBUG) << "Discovered endpoints - Interrupt IN: 0x" << std::hex
        << static_cast<int>(m_interruptInEndpoint) << ", Interrupt OUT: 0x"
        << static_cast<int>(m_interruptOutEndpoint) << ", Bulk IN: 0x"
        << static_cast<int>(m_bulkInEndpoint) << ", Bulk OUT: 0x"
        << static_cast<int>(m_bulkOutEndpoint) << std::dec << endLog;

    const bool hasInterruptEndpoints = (m_interruptInEndpoint != 0 && m_interruptOutEndpoint != 0
        && m_interruptInSize != 0 && m_interruptOutSize != 0);

    m_bulkWriteXfer = libusb_alloc_transfer(0);
    if (!m_bulkWriteXfer) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Failed to allocate bulk out transfer" << endLog;
        return -1;
    }

    // Allocate and set up interrupt transfers only when interrupt endpoints are present
    if (hasInterruptEndpoints) {
        m_inputInterruptXfer = libusb_alloc_transfer(0);
        if (!m_inputInterruptXfer) {
            log(ASTRA_LOG_LEVEL_ERROR) << "Failed to allocate input interrupt transfer" << endLog;
            libusb_free_transfer(m_bulkWriteXfer);
            m_bulkWriteXfer = nullptr;
            return -1;
        }

        m_outputInterruptXfer = libusb_alloc_transfer(0);
        if (!m_outputInterruptXfer) {
            log(ASTRA_LOG_LEVEL_ERROR) << "Failed to allocate output interrupt transfer" << endLog;
            libusb_free_transfer(m_inputInterruptXfer);
            m_inputInterruptXfer = nullptr;
            libusb_free_transfer(m_bulkWriteXfer);
            m_bulkWriteXfer = nullptr;
            return -1;
        }

        m_interruptInBuffer = new uint8_t[m_interruptInSize];
        m_interruptOutBuffer = new uint8_t[m_interruptOutSize];

        libusb_fill_interrupt_transfer(m_inputInterruptXfer, m_handle, m_interruptInEndpoint,
            m_interruptInBuffer, m_interruptInSize, HandleTransfer, this, 0);

        m_running.store(true);
        ret = libusb_submit_transfer(m_inputInterruptXfer);
        if (ret < 0) {
            log(ASTRA_LOG_LEVEL_ERROR) << "Failed to submit input interrupt transfer: " << libusb_error_name(ret) << endLog;
            m_running.store(false);
            delete[] m_interruptInBuffer;
            m_interruptInBuffer = nullptr;
            delete[] m_interruptOutBuffer;
            m_interruptOutBuffer = nullptr;
            libusb_free_transfer(m_inputInterruptXfer);
            m_inputInterruptXfer = nullptr;
            libusb_free_transfer(m_outputInterruptXfer);
            m_outputInterruptXfer = nullptr;
            libusb_free_transfer(m_bulkWriteXfer);
            m_bulkWriteXfer = nullptr;
            return ret;
        }

        log(ASTRA_LOG_LEVEL_DEBUG) << "Interrupt transfer submitted, interrupts will queue" << endLog;
    } else {
        // Bulk-only mode (e.g. fastboot device): mark running so Write() succeeds
        m_running.store(true);
        log(ASTRA_LOG_LEVEL_DEBUG) << "Opened in bulk-only mode (no interrupt endpoints)" << endLog;
    }

    return 0;
}

int LibUSBDevice::ReadBulk(uint8_t *data, size_t size, int *transferred, int timeoutMs)
{
    ASTRA_LOG;

    if (!m_running.load()) {
        return -1;
    }

    if (m_bulkInEndpoint == 0) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Bulk IN endpoint not available" << endLog;
        return -1;
    }

    int actualTransferred = 0;
    int ret = libusb_bulk_transfer(m_handle, m_bulkInEndpoint, data,
        static_cast<int>(size), &actualTransferred, static_cast<unsigned int>(timeoutMs));

    if (ret < 0 && ret != LIBUSB_ERROR_TIMEOUT) {
        // PIPE errors are expected when the device resets mid-transfer (e.g.
        // U-Boot disconnecting after receiving a command that triggers a reboot).
        const auto level = (ret == LIBUSB_ERROR_PIPE) ? ASTRA_LOG_LEVEL_DEBUG : ASTRA_LOG_LEVEL_ERROR;
        log(level) << "ReadBulk failed: " << libusb_error_name(ret) << endLog;
        return ret;
    }

    if (transferred != nullptr) {
        *transferred = actualTransferred;
    }

    return (ret == LIBUSB_ERROR_TIMEOUT && actualTransferred == 0) ? LIBUSB_ERROR_TIMEOUT : 0;
}

int LibUSBDevice::EnableInterrupts()
{
    ASTRA_LOG;
    return USBDevice::EnableInterrupts();
}

void LibUSBDevice::Close()
{
    ASTRA_LOG;

    m_writeCompleteCV.notify_all();

    StopCallbackWorker();

    std::lock_guard<std::mutex> lock(m_closeMutex);
    if (!m_shutdown.exchange(true))
    {
        m_running.store(false);

        // Cancel all transfers and track which ones need to complete
        bool waitForInputInterrupt = false;
        bool waitForOutputInterrupt = false;
        bool waitForBulkWrite = false;

        if (m_inputInterruptXfer) {
            int ret = libusb_cancel_transfer(m_inputInterruptXfer);
            if (ret == 0) {
                waitForInputInterrupt = true;
            }
        }

        if (m_outputInterruptXfer) {
            int ret = libusb_cancel_transfer(m_outputInterruptXfer);
            if (ret == 0) {
                waitForOutputInterrupt = true;
            }
        }

        if (m_bulkWriteXfer) {
            int ret = libusb_cancel_transfer(m_bulkWriteXfer);
            if (ret == 0) {
                waitForBulkWrite = true;
            }
        }

        // Wait for cancellation callbacks to complete.
        // If cancellation exceeds the soft timeout, continue waiting up to a hard timeout.
        if (waitForInputInterrupt || waitForOutputInterrupt || waitForBulkWrite) {
            auto allCancelled = [&]() {
                bool allDone = true;
                if (waitForInputInterrupt && !m_inputInterruptCancelled.load()) {
                    allDone = false;
                }
                if (waitForOutputInterrupt && !m_outputInterruptCancelled.load()) {
                    allDone = false;
                }
                if (waitForBulkWrite && !m_bulkWriteCancelled.load()) {
                    allDone = false;
                }
                return allDone;
            };

            std::unique_lock<std::mutex> lock(m_cancellationMutex);
            if (!m_cancellationCV.wait_for(lock, std::chrono::milliseconds(500), allCancelled)) {
                log(ASTRA_LOG_LEVEL_WARNING) << "Transfer cancellation exceeded 500ms; continuing to wait" << endLog;

                const auto hardDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                while (!allCancelled()) {
                    auto now = std::chrono::steady_clock::now();
                    if (now >= hardDeadline) {
                        break;
                    }

                    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(hardDeadline - now);
                    auto waitChunk = std::min<std::chrono::milliseconds>(remaining, std::chrono::milliseconds(200));
                    m_cancellationCV.wait_for(lock, waitChunk, allCancelled);
                }

                if (!allCancelled()) {
                    log(ASTRA_LOG_LEVEL_ERROR) << "Timed out waiting for transfer cancellation; pending transfers will not be freed" << endLog;
                }
            }
        }

        // Free transfers only when cancel callbacks completed (or cancel was not required).
        bool canFreeInputInterrupt = !waitForInputInterrupt || m_inputInterruptCancelled.load();
        bool canFreeOutputInterrupt = !waitForOutputInterrupt || m_outputInterruptCancelled.load();
        bool canFreeBulkWrite = !waitForBulkWrite || m_bulkWriteCancelled.load();

        if (m_inputInterruptXfer) {
            if (canFreeInputInterrupt) {
                libusb_free_transfer(m_inputInterruptXfer);
            } else {
                log(ASTRA_LOG_LEVEL_ERROR) << "Leaking input interrupt transfer to avoid unsafe free while cancellation is pending" << endLog;
            }
            m_inputInterruptXfer = nullptr;
        }

        if (m_outputInterruptXfer) {
            if (canFreeOutputInterrupt) {
                libusb_free_transfer(m_outputInterruptXfer);
            } else {
                log(ASTRA_LOG_LEVEL_ERROR) << "Leaking output interrupt transfer to avoid unsafe free while cancellation is pending" << endLog;
            }
            m_outputInterruptXfer = nullptr;
        }

        if (m_bulkWriteXfer) {
            if (canFreeBulkWrite) {
                libusb_free_transfer(m_bulkWriteXfer);
            } else {
                log(ASTRA_LOG_LEVEL_ERROR) << "Leaking bulk write transfer to avoid unsafe free while cancellation is pending" << endLog;
            }
            m_bulkWriteXfer = nullptr;
        }

        delete[] m_interruptInBuffer;
        m_interruptInBuffer = nullptr;

        delete[] m_interruptOutBuffer;
        m_interruptOutBuffer = nullptr;

        if (m_handle) {
            libusb_release_interface(m_handle, m_interfaceNumber);
            libusb_close(m_handle);
            m_handle = nullptr;
        }

        if (m_config) {
            libusb_free_config_descriptor(m_config);
            m_config = nullptr;
        }

        if (m_device) {
            libusb_unref_device(m_device);
            m_device = nullptr;
        }
    }
}

int LibUSBDevice::Write(uint8_t *data, size_t size, int *transferred)
{
    ASTRA_LOG;

    if (!m_running.load()) {
        return -1;
    }

    m_actualBytesWritten = 0;

    log(ASTRA_LOG_LEVEL_DEBUG) << "Writing to USB device" << endLog;
    log(ASTRA_LOG_LEVEL_DEBUG) << "  Bulk Out Endpoint: " << static_cast<int>(m_bulkOutEndpoint) << endLog;
    log(ASTRA_LOG_LEVEL_DEBUG) << "  Length: " << size << endLog;
    log(ASTRA_LOG_LEVEL_DEBUG) << "  Data: ";
    for (size_t i = 0; i < 16 && i < size; ++i) {
        log << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(data[i]) << " ";
    }
    log << std::dec << endLog;

    libusb_fill_bulk_transfer(m_bulkWriteXfer, m_handle, m_bulkOutEndpoint, data, size, HandleTransfer, this, m_bulkTransferTimeout);

    for (;;) {
        int ret = libusb_submit_transfer(m_bulkWriteXfer);
        if (ret < 0) {
            if (ret == LIBUSB_ERROR_TIMEOUT) {
                log(ASTRA_LOG_LEVEL_ERROR) << "USB transfer timed out" << endLog;
            } else if (ret == LIBUSB_ERROR_NO_DEVICE) {
                log(ASTRA_LOG_LEVEL_ERROR) << "USB device is no longer available" << endLog;
                m_running.store(false);
            } else if (ret == LIBUSB_ERROR_PIPE) {
                log(ASTRA_LOG_LEVEL_WARNING) << "Endpoint halted, clearing halt" << endLog;
                ret = libusb_clear_halt(m_handle, m_bulkOutEndpoint);
                if (ret < 0) {
                    log(ASTRA_LOG_LEVEL_ERROR) << "Failed to clear halt on endpoint: " << libusb_error_name(ret) << endLog;
                } else {
                    log(ASTRA_LOG_LEVEL_INFO) << "Halt cleared, retrying transfer" << endLog;
                    continue;
                }
            } else {
                log(ASTRA_LOG_LEVEL_ERROR) << "Failed to write to USB device: " << libusb_error_name(ret) << endLog;
            }
            return -1;
        }
        break;
    }

    {
        std::unique_lock<std::mutex> lock(m_writeCompleteMutex);
        m_writeCompleteCV.wait(lock, [this] {
            return !m_running.load() || m_writeComplete.load();
        });
    }

    const bool writeError = m_writeError.exchange(false);
    const bool writeComplete = m_writeComplete.exchange(false);

    if (!writeComplete) {
        // Woken by shutdown, not by transfer completion
        log(ASTRA_LOG_LEVEL_DEBUG) << "Write aborted: device shut down" << endLog;
        return -1;
    }

    *transferred = m_actualBytesWritten;

    log(ASTRA_LOG_LEVEL_DEBUG) << "Write Complete: bytes written: " << m_actualBytesWritten
        << (writeError ? " [ERROR]" : "") << endLog;

    return writeError ? -1 : 0;
}

int LibUSBDevice::WriteInterruptData(const uint8_t *data, size_t size)
{
    ASTRA_LOG;

    if (!m_running.load()) {
        return -1;
    }

    if (m_interruptOutEndpoint == 0 || m_interruptOutSize == 0) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Interrupt OUT endpoint not available (bulk-only mode)" << endLog;
        return -1;
    }

    // Parenthesized to avoid collision with the windows.h max() macro
    if (size > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Interrupt out data size too large: " << size << endLog;
        return -1;
    }

    log(ASTRA_LOG_LEVEL_DEBUG) << "Sending interrupt out transfer" << endLog;
    log(ASTRA_LOG_LEVEL_DEBUG) << "  Interrupt Out Endpoint: " << static_cast<int>(m_interruptOutEndpoint) << endLog;
    log(ASTRA_LOG_LEVEL_DEBUG) << "  Length: " << size << endLog;
    log(ASTRA_LOG_LEVEL_DEBUG) << "  Data: ";
    for (size_t i = 0; i < 16 && i < size; ++i) {
        log << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(data[i]) << " ";
    }
    log << std::dec << endLog;

    // Send synchronously from the caller's buffer.  The previous
    // implementation memcpy'd into a wMaxPacketSize staging buffer with no
    // bounds check, overflowing the heap for payloads larger than the
    // endpoint max packet size (e.g. long console flash commands).  The
    // synchronous API accepts arbitrary lengths (split into max-packet-size
    // packets by the host controller) and needs no staging buffer or
    // completion tracking.  Data is not modified; const_cast is required by
    // the libusb OUT-transfer signature.
    int transferred = 0;
    int ret = libusb_interrupt_transfer(m_handle, m_interruptOutEndpoint,
        const_cast<uint8_t *>(data), static_cast<int>(size), &transferred, 5000);
    if (ret < 0) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Output interrupt transfer failed: " << libusb_error_name(ret) << endLog;
        return -1;
    }

    if (static_cast<size_t>(transferred) != size) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Output interrupt transfer incomplete: " << transferred
            << " of " << size << " bytes" << endLog;
        return -1;
    }

    return 0;
}

uint16_t LibUSBDevice::GetVendorId() const
{
    if (m_device == nullptr) return 0;
    libusb_device_descriptor desc;
    int ret = libusb_get_device_descriptor(m_device, &desc);
    if (ret < 0) return 0;
    return desc.idVendor;
}

uint16_t LibUSBDevice::GetProductId() const
{
    if (m_device == nullptr) return 0;
    libusb_device_descriptor desc;
    int ret = libusb_get_device_descriptor(m_device, &desc);
    if (ret < 0) return 0;
    return desc.idProduct;
}

uint8_t LibUSBDevice::GetNumInterfaces() const
{
    if (m_config == nullptr) return 0;
    return m_config->bNumInterfaces;
}

void LibUSBDevice::SignalWriteFailure(struct libusb_transfer *transfer)
{
    if (transfer->type != LIBUSB_TRANSFER_TYPE_BULK || transfer->endpoint != m_bulkOutEndpoint) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_writeCompleteMutex);
        m_writeError.store(true);
        m_writeComplete.store(true);
    }
    m_writeCompleteCV.notify_one();
}

void LibUSBDevice::ClearHaltAndResubmit(struct libusb_transfer *transfer)
{
    ASTRA_LOG;

    int ret = libusb_clear_halt(m_handle, transfer->endpoint);
    if (ret < 0) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Failed to clear halt on endpoint 0x" << std::hex
            << static_cast<int>(transfer->endpoint) << std::dec << ": "
            << libusb_error_name(ret) << endLog;

        if (ret == LIBUSB_ERROR_NO_DEVICE) {
            m_running.store(false);
            if (m_usbEventCallback) {
                m_usbEventCallback(USB_DEVICE_EVENT_NO_DEVICE, nullptr, 0);
            }
        } else if (m_usbEventCallback) {
            m_usbEventCallback(USB_DEVICE_EVENT_TRANSFER_ERROR, nullptr, 0);
        }

        SignalWriteFailure(transfer);
        return;
    }

    log(ASTRA_LOG_LEVEL_INFO) << "Halt cleared, resubmitting transfer" << endLog;

    if (!m_running.load()) {
        log(ASTRA_LOG_LEVEL_DEBUG) << "Not resubmitting after clear halt: device is shutting down" << endLog;
        SignalWriteFailure(transfer);
        return;
    }

    ret = libusb_submit_transfer(transfer);
    if (ret < 0) {
        log(ASTRA_LOG_LEVEL_ERROR) << "Failed to resubmit transfer after clearing halt: "
            << libusb_error_name(ret) << endLog;
        SignalWriteFailure(transfer);
        if (m_usbEventCallback) {
            m_usbEventCallback(USB_DEVICE_EVENT_TRANSFER_ERROR, nullptr, 0);
        }
    }
}

void LibUSBDevice::HandleTransfer(struct libusb_transfer *transfer)
{
    ASTRA_LOG;

    LibUSBDevice *device = static_cast<LibUSBDevice*>(transfer->user_data);

    bool resubmit = false;

    auto queueEvent = [device](USBDevice::USBEvent event, uint8_t *buf, size_t size) {
        CallbackEvent cbEvent;
        cbEvent.event = event;
        if (buf && size > 0) {
            cbEvent.data.assign(buf, buf + size);
        }
        std::lock_guard<std::mutex> lock(device->m_callbackQueueMutex);
        device->m_callbackQueue.push(std::move(cbEvent));
        device->m_callbackQueueCV.notify_one();
    };

    if (transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        if (transfer->type == LIBUSB_TRANSFER_TYPE_BULK) {
            if (transfer->endpoint == device->m_bulkOutEndpoint) {
                {
                    std::lock_guard<std::mutex> lock(device->m_writeCompleteMutex);
                    device->m_actualBytesWritten = transfer->actual_length;
                    device->m_writeComplete.store(true);
                }
                device->m_writeCompleteCV.notify_one();
            }
        } else if (transfer->type == LIBUSB_TRANSFER_TYPE_INTERRUPT) {
            if (transfer->endpoint == device->m_interruptInEndpoint) {
                log(ASTRA_LOG_LEVEL_DEBUG) << "Received Interrupt" << endLog;
                queueEvent(USB_DEVICE_EVENT_INTERRUPT, transfer->buffer, transfer->actual_length);
            }
            resubmit = true;
        }
    } else if (transfer->status == LIBUSB_TRANSFER_NO_DEVICE) {
        device->m_running.store(false);
        log(ASTRA_LOG_LEVEL_INFO) << "Device is no longer there during transfer: " << libusb_error_name(transfer->status) << endLog;

        // Set cancellation flag so Close() doesn't timeout waiting
        {
            std::lock_guard<std::mutex> lock(device->m_cancellationMutex);
            if (transfer->type == LIBUSB_TRANSFER_TYPE_INTERRUPT) {
                if (transfer->endpoint == device->m_interruptInEndpoint) {
                    device->m_inputInterruptCancelled.store(true);
                } else if (transfer->endpoint == device->m_interruptOutEndpoint) {
                    device->m_outputInterruptCancelled.store(true);
                }
            } else if (transfer->type == LIBUSB_TRANSFER_TYPE_BULK) {
                if (transfer->endpoint == device->m_bulkOutEndpoint) {
                    device->m_bulkWriteCancelled.store(true);
                }
            }
        }
        device->m_cancellationCV.notify_one();

        // Unblock any Write() waiting on this bulk OUT transfer
        device->SignalWriteFailure(transfer);

        queueEvent(USB_DEVICE_EVENT_NO_DEVICE, nullptr, 0);
    } else if (transfer->status == LIBUSB_TRANSFER_CANCELLED) {
        device->m_running.store(false);
        log(ASTRA_LOG_LEVEL_DEBUG) << "Transfer cancelled" << endLog;

        // Set cancellation flag for the specific transfer and notify
        {
            std::lock_guard<std::mutex> lock(device->m_cancellationMutex);
            if (transfer->type == LIBUSB_TRANSFER_TYPE_INTERRUPT) {
                if (transfer->endpoint == device->m_interruptInEndpoint) {
                    device->m_inputInterruptCancelled.store(true);
                } else if (transfer->endpoint == device->m_interruptOutEndpoint) {
                    device->m_outputInterruptCancelled.store(true);
                }
            } else if (transfer->type == LIBUSB_TRANSFER_TYPE_BULK) {
                if (transfer->endpoint == device->m_bulkOutEndpoint) {
                    device->m_bulkWriteCancelled.store(true);
                }
            }
        }
        device->m_cancellationCV.notify_one();

        // Unblock any Write() waiting on this bulk OUT transfer
        device->SignalWriteFailure(transfer);

        queueEvent(USB_DEVICE_EVENT_TRANSFER_CANCELED, nullptr, 0);
    } else if (transfer->status == LIBUSB_TRANSFER_STALL) {
        log(ASTRA_LOG_LEVEL_WARNING) << "Endpoint stalled, scheduling clear halt" << endLog;

        // Do NOT clear the halt here.  libusb_clear_halt() is a synchronous
        // control transfer, and this callback runs on the event-handling
        // thread: the synchronous call would wait for events that only this
        // thread can deliver, deadlocking it.  Hand the clear-and-resubmit to
        // the callback worker thread instead, which Close() joins before it
        // cancels or frees any transfer, so the transfer stays valid.
        device->QueueCallbackAction([device, transfer]() {
            device->ClearHaltAndResubmit(transfer);
        });
    } else {
        log(ASTRA_LOG_LEVEL_ERROR) << "Transfer failed: " << libusb_error_name(transfer->status) << endLog;
        device->SignalWriteFailure(transfer);
        queueEvent(USB_DEVICE_EVENT_TRANSFER_ERROR, nullptr, 0);
    }

    if (resubmit && device->m_running.load()) {
        log(ASTRA_LOG_LEVEL_DEBUG) << "Resubmitting transfer" << endLog;
        int ret = libusb_submit_transfer(transfer);
        if (ret < 0) {
            log(ASTRA_LOG_LEVEL_ERROR) << "Failed to submit transfer: " << libusb_error_name(ret) << endLog;
            queueEvent(USB_DEVICE_EVENT_TRANSFER_ERROR, nullptr, 0);
        }
    }
}
