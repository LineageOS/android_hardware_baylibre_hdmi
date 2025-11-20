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

#define LOG_TAG "android.hardware.tv.hdmi.cec"

#include <android-base/logging.h>
#include <android-base/properties.h>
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

#include "HdmiCec.h"

using ndk::ScopedAStatus;
using ::android::base::GetIntProperty;

namespace android {
namespace hardware {
namespace tv {
namespace hdmi {
namespace cec {
namespace implementation {

void HdmiCec::serviceDied(void* cookie) {
    ALOGE("HdmiCec service died");
    auto hdmiCec = static_cast<HdmiCec*>(cookie);
    hdmiCec->closeCallback();
}

int HdmiCec::initCecDevice() {
    struct cec_caps caps = {};
    struct cec_log_addrs laddrs = {};
    uint32_t mode;
    int ret;

    mCecFd = open(CEC_DEVICE_PATH, O_RDWR);
    if (mCecFd < 0) {
        ALOGE("Failed to open %s: %s", CEC_DEVICE_PATH, strerror(errno));
        return -1;
    }

    // Ensure the CEC device supports required capabilities
    ret = ioctl(mCecFd, CEC_ADAP_G_CAPS, &caps);
    if (ret) {
        ALOGE("Failed to get CEC capabilities: %s", strerror(errno));
        close(mCecFd);
        mCecFd = -1;
        return -1;
    }

    if (!(caps.capabilities & (CEC_CAP_LOG_ADDRS | CEC_CAP_TRANSMIT | CEC_CAP_PASSTHROUGH))) {
        ALOGE("Wrong CEC adapter capabilities: %x", caps.capabilities);
        close(mCecFd);
        mCecFd = -1;
        return -1;
    }

    // Set exclusive follower mode with passthrough
    mode = CEC_MODE_INITIATOR | CEC_MODE_EXCL_FOLLOWER_PASSTHRU;
    ret = ioctl(mCecFd, CEC_S_MODE, &mode);
    if (ret) {
        ALOGE("Failed to set CEC mode: %s", strerror(errno));
        close(mCecFd);
        mCecFd = -1;
        return -1;
    }

    // Get device configuration from properties
    mDeviceType = GetIntProperty("ro.hdmi.device_type", 4 /* CEC_DEVICE_PLAYBACK */);
    mCecVendorId = GetIntProperty("ro.hdmi.vendor_id", 0x000c03 /* HDMI LLC vendor ID */);
    mCecVersion = GetIntProperty("ro.hdmi.cec_version", 0x05 /* CEC 1.4 */);

    ALOGD("CEC device initialized: type=%d, vendor_id=0x%04x, version=0x%02x",
          mDeviceType, mCecVendorId, mCecVersion);

    // Clear any existing logical addresses
    memset(&laddrs, 0, sizeof(laddrs));
    ret = ioctl(mCecFd, CEC_ADAP_S_LOG_ADDRS, &laddrs);
    if (ret) {
        ALOGE("Failed to clear logical addresses: %s", strerror(errno));
        close(mCecFd);
        mCecFd = -1;
        return -1;
    }

    // Create exit eventfd
    mExitFd = eventfd(0, EFD_NONBLOCK);
    if (mExitFd < 0) {
        ALOGE("Failed to create eventfd: %s", strerror(errno));
        close(mCecFd);
        mCecFd = -1;
        return -1;
    }

    pthread_mutex_init(&mOptionsLock, NULL);

    return 0;
}

ScopedAStatus HdmiCec::addLogicalAddress(CecLogicalAddress addr, Result* _aidl_return) {
    struct cec_log_addrs laddrs = {};
    unsigned int la_type = CEC_LOG_ADDR_TYPE_UNREGISTERED;
    unsigned int all_dev_types = 0;
    unsigned int prim_type = 0xff;
    int ret;

    ALOGD("addLogicalAddress: %d", static_cast<int>(addr));

    if (mCecFd < 0) {
        ALOGE("CEC device not initialized");
        *_aidl_return = Result::FAILURE_NOT_SUPPORTED;
        return ScopedAStatus::ok();
    }

    // Get current logical addresses
    ret = ioctl(mCecFd, CEC_ADAP_G_LOG_ADDRS, &laddrs);
    if (ret) {
        ALOGE("Failed to get logical addresses: %s", strerror(errno));
        *_aidl_return = Result::FAILURE_BUSY;
        return ScopedAStatus::ok();
    }

    memset(&laddrs, 0, sizeof(laddrs));
    laddrs.cec_version = mCecVersion;
    laddrs.vendor_id = mCecVendorId;

    // Map logical address to type based on CEC spec
    int logAddr = static_cast<int>(addr);
    switch (logAddr) {
        case 0:  // TV
            prim_type = CEC_OP_PRIM_DEVTYPE_TV;
            la_type = CEC_LOG_ADDR_TYPE_TV;
            all_dev_types = CEC_OP_ALL_DEVTYPE_TV;
            break;
        case 1:
        case 2:
        case 9:  // Recording Device 1, 2, 3
            prim_type = CEC_OP_PRIM_DEVTYPE_RECORD;
            la_type = CEC_LOG_ADDR_TYPE_RECORD;
            all_dev_types = CEC_OP_ALL_DEVTYPE_RECORD;
            break;
        case 3:
        case 6:
        case 7:
        case 10:  // Tuner 1, 2, 3, 4
            prim_type = CEC_OP_PRIM_DEVTYPE_TUNER;
            la_type = CEC_LOG_ADDR_TYPE_TUNER;
            all_dev_types = CEC_OP_ALL_DEVTYPE_TUNER;
            break;
        case 4:
        case 8:
        case 11:  // Playback Device 1, 2, 3
            prim_type = CEC_OP_PRIM_DEVTYPE_PLAYBACK;
            la_type = CEC_LOG_ADDR_TYPE_PLAYBACK;
            all_dev_types = CEC_OP_ALL_DEVTYPE_PLAYBACK;
            laddrs.flags = CEC_LOG_ADDRS_FL_ALLOW_RC_PASSTHRU;
            break;
        case 5:  // Audio System
            prim_type = CEC_OP_PRIM_DEVTYPE_AUDIOSYSTEM;
            la_type = CEC_LOG_ADDR_TYPE_AUDIOSYSTEM;
            all_dev_types = CEC_OP_ALL_DEVTYPE_AUDIOSYSTEM;
            break;
        case 14:  // Processor/Switch (Specific Use)
            prim_type = CEC_OP_PRIM_DEVTYPE_PROCESSOR;
            la_type = CEC_LOG_ADDR_TYPE_SPECIFIC;
            all_dev_types = CEC_OP_ALL_DEVTYPE_SWITCH;
            break;
        default:
            laddrs.flags = CEC_LOG_ADDRS_FL_ALLOW_UNREG_FALLBACK;
            break;
    }

    laddrs.num_log_addrs = 1;
    laddrs.log_addr[0] = logAddr;
    laddrs.log_addr_type[0] = la_type;
    laddrs.primary_device_type[0] = prim_type;
    laddrs.all_device_types[0] = all_dev_types;
    laddrs.features[0][0] = 0;
    laddrs.features[0][1] = 0;

    ret = ioctl(mCecFd, CEC_ADAP_S_LOG_ADDRS, &laddrs);
    if (ret) {
        ALOGE("Failed to set logical address: %s", strerror(errno));
        *_aidl_return = Result::FAILURE_BUSY;
        return ScopedAStatus::ok();
    }

    ALOGD("Logical address set successfully, mask=0x%x", laddrs.log_addr_mask);
    *_aidl_return = Result::SUCCESS;
    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::clearLogicalAddress() {
    struct cec_log_addrs laddrs = {};
    int ret;

    ALOGD("clearLogicalAddress");

    if (mCecFd < 0) {
        return ScopedAStatus::ok();
    }

    memset(&laddrs, 0, sizeof(laddrs));
    ret = ioctl(mCecFd, CEC_ADAP_S_LOG_ADDRS, &laddrs);
    if (ret) {
        ALOGE("Failed to clear logical addresses: %s", strerror(errno));
    }

    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::enableAudioReturnChannel(int32_t portId __unused, bool enable __unused) {
    // ARC not supported
    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::getCecVersion(int32_t* _aidl_return) {
    *_aidl_return = mCecVersion;
    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::getPhysicalAddress(int32_t* _aidl_return) {
    uint16_t addr = 0xFFFF;
    int ret;

    if (mCecFd >= 0) {
        ret = ioctl(mCecFd, CEC_ADAP_G_PHYS_ADDR, &addr);
        if (ret) {
            ALOGE("Failed to get physical address: %s", strerror(errno));
        }
        mPhysicalAddress = addr;
    }

    *_aidl_return = mPhysicalAddress;
    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::getVendorId(int32_t* _aidl_return) {
    *_aidl_return = mCecVendorId;
    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::sendMessage(const CecMessage& message, SendMessageResult* _aidl_return) {
    struct cec_msg cec_msg = {};
    int ret;

    pthread_mutex_lock(&mOptionsLock);
    bool cec_enabled = mOptionEnableCec;
    pthread_mutex_unlock(&mOptionsLock);

    if (!cec_enabled) {
        ALOGW("CEC is disabled, cannot send message");
        *_aidl_return = SendMessageResult::FAIL;
        return ScopedAStatus::ok();
    }

    if (mCecFd < 0) {
        ALOGE("CEC device not initialized");
        *_aidl_return = SendMessageResult::FAIL;
        return ScopedAStatus::ok();
    }

    ALOGD("sendMessage: initiator=%d, destination=%d, length=%zu",
          static_cast<int>(message.initiator), static_cast<int>(message.destination),
          message.body.size());

    memset(&cec_msg, 0, sizeof(cec_msg));
    cec_msg.msg[0] = (static_cast<uint8_t>(message.initiator) << 4) |
                     static_cast<uint8_t>(message.destination);

    size_t length = std::min(message.body.size(), static_cast<size_t>(CEC_MAX_MSG_SIZE - 1));
    for (size_t i = 0; i < length; i++) {
        cec_msg.msg[i + 1] = static_cast<uint8_t>(message.body[i]);
    }
    cec_msg.len = length + 1;

    ret = ioctl(mCecFd, CEC_TRANSMIT, &cec_msg);
    if (ret) {
        ALOGE("Failed to transmit CEC message: %s", strerror(errno));
        *_aidl_return = SendMessageResult::FAIL;
        return ScopedAStatus::ok();
    }

    ALOGD("CEC message sent, tx_status=0x%x", cec_msg.tx_status);

    switch (cec_msg.tx_status) {
        case CEC_TX_STATUS_OK:
            *_aidl_return = SendMessageResult::SUCCESS;
            break;
        case CEC_TX_STATUS_ARB_LOST:
            *_aidl_return = SendMessageResult::BUSY;
            break;
        case CEC_TX_STATUS_NACK:
            *_aidl_return = SendMessageResult::NACK;
            break;
        default:
            if (cec_msg.tx_status & CEC_TX_STATUS_NACK)
                *_aidl_return = SendMessageResult::NACK;
            else
                *_aidl_return = SendMessageResult::FAIL;
            break;
    }

    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::setCallback(const std::shared_ptr<IHdmiCecCallback>& callback) {
    ALOGD("setCallback");

    closeCallback();

    if (callback != nullptr) {
        mCallback = callback;
        mDeathRecipient =
                ndk::ScopedAIBinder_DeathRecipient(AIBinder_DeathRecipient_new(serviceDied));
        AIBinder_linkToDeath(callback->asBinder().get(), mDeathRecipient.get(), this);

        // Start event thread
        pthread_create(&mThreadId, NULL, __threadLoop, this);
        pthread_setname_np(mThreadId, "hdmi_cec_loop");
    }

    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::setLanguage(const std::string& language) {
    if (language.size() != 3) {
        ALOGE("Wrong language code: expected 3 letters, got %zu", language.size());
        return ScopedAStatus::ok();
    }

    const char* languageStr = language.c_str();
    int convertedLanguage = ((languageStr[0] & 0xFF) << 16) |
                           ((languageStr[1] & 0xFF) << 8) |
                           (languageStr[2] & 0xFF);

    pthread_mutex_lock(&mOptionsLock);
    mOptionLanguage = convertedLanguage;
    pthread_mutex_unlock(&mOptionsLock);

    ALOGD("setLanguage: %s (0x%06x)", language.c_str(), convertedLanguage);

    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::enableWakeupByOtp(bool value) {
    pthread_mutex_lock(&mOptionsLock);
    mOptionWakeUp = value;
    pthread_mutex_unlock(&mOptionsLock);

    ALOGD("enableWakeupByOtp: %d", value);

    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::enableCec(bool value) {
    pthread_mutex_lock(&mOptionsLock);
    mOptionEnableCec = value;
    pthread_mutex_unlock(&mOptionsLock);

    ALOGD("enableCec: %d", value);

    return ScopedAStatus::ok();
}

ScopedAStatus HdmiCec::enableSystemCecControl(bool value) {
    pthread_mutex_lock(&mOptionsLock);
    mOptionSystemCecControl = value;
    pthread_mutex_unlock(&mOptionsLock);

    ALOGD("enableSystemCecControl: %d", value);

    return ScopedAStatus::ok();
}

bool HdmiCec::isTransferableInSleep(const CecMessage& message) {
    if (message.body.size() == 0) {
        return false;
    }

    int opcode = message.body[0];

    // Power UI commands
    if (opcode == 0x44 && message.body.size() >= 2) {  // USER_CONTROL_PRESSED
        int ui_command = message.body[1];
        switch (ui_command) {
            case 0x40:  // POWER
            case 0x09:  // DEVICE_ROOT_MENU
            case 0x6D:  // POWER_ON_FUNCTION
                return true;
        }
    }

    // Always transferable opcodes
    switch (opcode) {
        case 0x00:  // FEATURE_ABORT
        case 0x87:  // DEVICE_VENDOR_ID
        case 0x9F:  // GET_CEC_VERSION
        case 0x91:  // GET_MENU_LANGUAGE
        case 0x8F:  // GIVE_DEVICE_POWER_STATUS
        case 0x8C:  // GIVE_DEVICE_VENDOR_ID
        case 0x46:  // GIVE_OSD_NAME
        case 0x83:  // GIVE_PHYSICAL_ADDRESS
        case 0x84:  // REPORT_PHYSICAL_ADDRESS
        case 0x90:  // REPORT_POWER_STATUS
        case 0x47:  // SET_OSD_NAME
        case 0x42:  // DECK_CONTROL
        case 0x41:  // PLAY
            return true;
        default:
            return false;
    }
}

void HdmiCec::handleCecMessage(unsigned char* msgBuf, int msgSize) {
    if (msgSize < 1 || mCallback == nullptr) {
        return;
    }

    CecMessage message;
    message.initiator = static_cast<CecLogicalAddress>((msgBuf[0] >> 4) & 0xf);
    message.destination = static_cast<CecLogicalAddress>(msgBuf[0] & 0xf);

    if (msgSize > 1) {
        message.body.resize(msgSize - 1);
        for (int i = 1; i < msgSize; i++) {
            message.body[i - 1] = static_cast<uint8_t>(msgBuf[i]);
        }
    }

    ALOGD("CEC message received: initiator=%d, destination=%d, length=%zu",
          static_cast<int>(message.initiator), static_cast<int>(message.destination),
          message.body.size());

    pthread_mutex_lock(&mOptionsLock);
    bool system_control = mOptionSystemCecControl;
    pthread_mutex_unlock(&mOptionsLock);

    // Filter messages in standby mode
    if (!system_control && !isTransferableInSleep(message)) {
        ALOGD("Filtering message in standby mode");
        return;
    }

    mCallback->onCecMessage(message);
}

void HdmiCec::handleHotplugEvent(bool connected) {
    ALOGD("Hotplug event detected: %s", connected ? "connected" : "disconnected");

    // Update physical address
    // Note: Hotplug callbacks are handled by the Connection HAL, not CEC HAL
    uint16_t addr = 0xFFFF;
    if (mCecFd >= 0) {
        int ret = ioctl(mCecFd, CEC_ADAP_G_PHYS_ADDR, &addr);
        if (ret == 0) {
            mPhysicalAddress = addr;
            ALOGD("Physical address updated to 0x%04x", mPhysicalAddress);
        }
    }
}

void* HdmiCec::__threadLoop(void* user) {
    HdmiCec* const self = static_cast<HdmiCec*>(user);
    self->threadLoop();
    return 0;
}

void HdmiCec::threadLoop() {
    ALOGD("CEC event thread started");

    struct pollfd fds[3] = {
        { mCecFd, POLLIN, 0 },
        { mCecFd, POLLERR, 0 },
        { mExitFd, POLLIN, 0 },
    };

    while (mCecThreadRun) {
        fds[0].revents = 0;
        fds[1].revents = 0;
        fds[2].revents = 0;

        int ret = poll(fds, 3, -1);

        if (ret <= 0) {
            continue;
        }

        // Exit requested
        if (fds[2].revents & POLLIN) {
            break;
        }

        // CEC event
        if (fds[1].revents & POLLERR) {
            struct cec_event ev;
            ret = ioctl(mCecFd, CEC_DQEVENT, &ev);
            if (ret) {
                continue;
            }

            pthread_mutex_lock(&mOptionsLock);
            bool cec_enabled = mOptionEnableCec;
            pthread_mutex_unlock(&mOptionsLock);

            if (!cec_enabled) {
                continue;
            }

            if (ev.event == CEC_EVENT_STATE_CHANGE) {
                bool connected = (ev.state_change.phys_addr != CEC_PHYS_ADDR_INVALID);
                handleHotplugEvent(connected);
            }
        }

        // CEC message received
        if (fds[0].revents & POLLIN) {
            struct cec_msg msg = {};
            ret = ioctl(mCecFd, CEC_RECEIVE, &msg);
            if (ret) {
                ALOGE("Failed to receive CEC message: %s", strerror(errno));
                continue;
            }

            if (msg.rx_status != CEC_RX_STATUS_OK) {
                ALOGD("CEC message received with bad status: 0x%x", msg.rx_status);
                continue;
            }

            pthread_mutex_lock(&mOptionsLock);
            bool cec_enabled = mOptionEnableCec;
            pthread_mutex_unlock(&mOptionsLock);

            if (!cec_enabled) {
                continue;
            }

            handleCecMessage(msg.msg, msg.len);
        }
    }

    ALOGD("CEC event thread exited");
}

HdmiCec::HdmiCec() {
    ALOGD("Initializing HDMI CEC HAL");
    mCallback = nullptr;
    mDeathRecipient = ndk::ScopedAIBinder_DeathRecipient(nullptr);

    if (initCecDevice() != 0) {
        ALOGE("Failed to initialize CEC device");
    }
}

void HdmiCec::closeCallback() {
    if (mCallback != nullptr) {
        ALOGD("Closing callback");
        mCallback = nullptr;
        mDeathRecipient = ndk::ScopedAIBinder_DeathRecipient(nullptr);
        mCecThreadRun = false;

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

HdmiCec::~HdmiCec() {
    ALOGD("Shutting down HDMI CEC HAL");
    closeCallback();

    if (mCecFd >= 0) {
        close(mCecFd);
        mCecFd = -1;
    }

    if (mExitFd >= 0) {
        close(mExitFd);
        mExitFd = -1;
    }

    pthread_mutex_destroy(&mOptionsLock);
}

}  // namespace implementation
}  // namespace cec
}  // namespace hdmi
}  // namespace tv
}  // namespace hardware
}  // namespace android
