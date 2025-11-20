/*
 * Copyright (C) 2022 The Android Open Source Project
 * Copyright (C) 2025 BayLibre, SAS.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "android.hardware.tv.hdmi.connection"

#include <android-base/logging.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/cec.h>
#include <utils/Log.h>

#include "HdmiConnection.h"

using ndk::ScopedAStatus;

namespace android {
namespace hardware {
namespace tv {
namespace hdmi {
namespace connection {
namespace implementation {

void HdmiConnection::serviceDied(void* cookie) {
    ALOGE("HdmiConnection service died");
    auto hdmi = static_cast<HdmiConnection*>(cookie);
    hdmi->stopThread();
}

int HdmiConnection::initCecDevice() {
    struct cec_caps caps = {};
    int ret;

    mCecFd = open(CEC_DEVICE_PATH, O_RDWR);
    if (mCecFd < 0) {
        ALOGE("Failed to open %s: %s", CEC_DEVICE_PATH, strerror(errno));
        return -1;
    }

    // Get CEC capabilities
    ret = ioctl(mCecFd, CEC_ADAP_G_CAPS, &caps);
    if (ret) {
        ALOGE("Failed to get CEC capabilities: %s", strerror(errno));
        close(mCecFd);
        mCecFd = -1;
        return -1;
    }

    ALOGD("CEC device opened for connection HAL");

    // Create exit eventfd
    mExitFd = eventfd(0, EFD_NONBLOCK);
    if (mExitFd < 0) {
        ALOGE("Failed to create eventfd: %s", strerror(errno));
        close(mCecFd);
        mCecFd = -1;
        return -1;
    }

    return 0;
}

ScopedAStatus HdmiConnection::getPortInfo(std::vector<HdmiPortInfo>* _aidl_return) {
    // Update physical address from CEC device
    if (mCecFd >= 0) {
        uint16_t addr = 0xFFFF;
        int ret = ioctl(mCecFd, CEC_ADAP_G_PHYS_ADDR, &addr);
        if (ret == 0) {
            mPhysicalAddress = addr;
            mPortInfos[0].physicalAddress = mPhysicalAddress;
        }
    }

    *_aidl_return = mPortInfos;
    return ScopedAStatus::ok();
}

ScopedAStatus HdmiConnection::isConnected(int32_t portId, bool* _aidl_return) {
    if (portId > mTotalPorts || portId < 1) {
        *_aidl_return = false;
        return ScopedAStatus::ok();
    }

    // Update connection status from CEC device
    if (mCecFd >= 0) {
        uint16_t addr = 0xFFFF;
        int ret = ioctl(mCecFd, CEC_ADAP_G_PHYS_ADDR, &addr);
        if (ret == 0) {
            // If physical address is not invalid, we're connected
            mPortConnectionStatus[portId - 1] = (addr != CEC_PHYS_ADDR_INVALID);
        }
    }

    *_aidl_return = mPortConnectionStatus[portId - 1];
    return ScopedAStatus::ok();
}

ScopedAStatus HdmiConnection::setCallback(
        const std::shared_ptr<IHdmiConnectionCallback>& callback) {
    ALOGD("setCallback");

    if (mCallback != nullptr) {
        stopThread();
    }

    if (callback != nullptr) {
        mCallback = callback;
        mDeathRecipient =
                ndk::ScopedAIBinder_DeathRecipient(AIBinder_DeathRecipient_new(serviceDied));
        AIBinder_linkToDeath(callback->asBinder().get(), mDeathRecipient.get(), this);

        // Start event thread
        pthread_create(&mThreadId, NULL, __threadLoop, this);
        pthread_setname_np(mThreadId, "hdmi_conn_loop");
    }

    return ScopedAStatus::ok();
}

ScopedAStatus HdmiConnection::setHpdSignal(HpdSignal signal, int32_t portId) {
    if (portId > mTotalPorts || portId < 1) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    if (!mHdmiThreadRun) {
        return ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(Result::FAILURE_INVALID_STATE));
    }

    mHpdSignal[portId - 1] = signal;
    ALOGD("setHpdSignal: port=%d, signal=%d", portId, static_cast<int>(signal));

    return ScopedAStatus::ok();
}

ScopedAStatus HdmiConnection::getHpdSignal(int32_t portId, HpdSignal* _aidl_return) {
    if (portId > mTotalPorts || portId < 1) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    *_aidl_return = mHpdSignal[portId - 1];
    return ScopedAStatus::ok();
}

void HdmiConnection::handleHotplugEvent(bool connected, int32_t portId) {
    if (mCallback == nullptr) {
        return;
    }

    ALOGD("Hotplug event: port=%d, connected=%d", portId, connected);

    // Update connection status
    if (portId >= 1 && portId <= mTotalPorts) {
        mPortConnectionStatus[portId - 1] = connected;

        // Update physical address
        if (mCecFd >= 0) {
            uint16_t addr = 0xFFFF;
            int ret = ioctl(mCecFd, CEC_ADAP_G_PHYS_ADDR, &addr);
            if (ret == 0) {
                mPhysicalAddress = addr;
                mPortInfos[portId - 1].physicalAddress = mPhysicalAddress;
                ALOGD("Physical address updated: 0x%04x", mPhysicalAddress);
            }
        }

        mCallback->onHotplugEvent(connected, portId);
    }
}

void* HdmiConnection::__threadLoop(void* user) {
    HdmiConnection* const self = static_cast<HdmiConnection*>(user);
    self->threadLoop();
    return 0;
}

void HdmiConnection::threadLoop() {
    ALOGD("HDMI Connection event thread started");

    struct pollfd fds[2] = {
        { mCecFd, POLLERR, 0 },
        { mExitFd, POLLIN, 0 },
    };

    while (mHdmiThreadRun) {
        fds[0].revents = 0;
        fds[1].revents = 0;

        int ret = poll(fds, 2, -1);

        if (ret <= 0) {
            continue;
        }

        // Exit requested
        if (fds[1].revents & POLLIN) {
            break;
        }

        // CEC event (hotplug)
        if (fds[0].revents & POLLERR) {
            struct cec_event ev;
            ret = ioctl(mCecFd, CEC_DQEVENT, &ev);
            if (ret) {
                continue;
            }

            if (ev.event == CEC_EVENT_STATE_CHANGE) {
                bool connected = (ev.state_change.phys_addr != CEC_PHYS_ADDR_INVALID);
                handleHotplugEvent(connected, 1);  // portId = 1
            }
        }
    }

    ALOGD("HDMI Connection event thread exited");
}

HdmiConnection::HdmiConnection() {
    ALOGD("Initializing HDMI Connection HAL");
    mCallback = nullptr;
    mDeathRecipient = ndk::ScopedAIBinder_DeathRecipient(nullptr);

    // Initialize port information
    mPortInfos.resize(mTotalPorts);
    mPortConnectionStatus.resize(mTotalPorts);
    mHpdSignal.resize(mTotalPorts);

    mPortInfos[0] = {
        .type = HdmiPortType::OUTPUT,
        .portId = static_cast<uint32_t>(1),
        .cecSupported = true,
        .arcSupported = false,
        .eArcSupported = false,
        .physicalAddress = mPhysicalAddress
    };
    mPortConnectionStatus[0] = false;
    mHpdSignal[0] = HpdSignal::HDMI_HPD_PHYSICAL;

    if (initCecDevice() != 0) {
        ALOGE("Failed to initialize CEC device for connection HAL");
    }
}

void HdmiConnection::stopThread() {
    if (mCallback != nullptr) {
        ALOGD("Stopping connection thread");
        mCallback = nullptr;
        mDeathRecipient = ndk::ScopedAIBinder_DeathRecipient(nullptr);
        mHdmiThreadRun = false;

        if (mExitFd >= 0) {
            uint64_t tmp = 1;
            write(mExitFd, &tmp, sizeof(tmp));
        }

        if (mThreadId != 0) {
            pthread_join(mThreadId, NULL);
            mThreadId = 0;
        }
    }
}

HdmiConnection::~HdmiConnection() {
    ALOGD("Shutting down HDMI Connection HAL");
    stopThread();

    if (mCecFd >= 0) {
        close(mCecFd);
        mCecFd = -1;
    }

    if (mExitFd >= 0) {
        close(mExitFd);
        mExitFd = -1;
    }
}

}  // namespace implementation
}  // namespace connection
}  // namespace hdmi
}  // namespace tv
}  // namespace hardware
}  // namespace android
