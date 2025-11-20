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

#include <aidl/android/hardware/tv/hdmi/cec/BnHdmiCec.h>
#include <algorithm>
#include <vector>

using namespace std;

namespace android {
namespace hardware {
namespace tv {
namespace hdmi {
namespace cec {
namespace implementation {

using ::aidl::android::hardware::tv::hdmi::cec::BnHdmiCec;
using ::aidl::android::hardware::tv::hdmi::cec::CecLogicalAddress;
using ::aidl::android::hardware::tv::hdmi::cec::CecMessage;
using ::aidl::android::hardware::tv::hdmi::cec::IHdmiCec;
using ::aidl::android::hardware::tv::hdmi::cec::IHdmiCecCallback;
using ::aidl::android::hardware::tv::hdmi::cec::Result;
using ::aidl::android::hardware::tv::hdmi::cec::SendMessageResult;

#define CEC_DEVICE_PATH "/dev/cec0"

struct HdmiCec : public BnHdmiCec {
    HdmiCec();
    ~HdmiCec();
    ::ndk::ScopedAStatus addLogicalAddress(CecLogicalAddress addr, Result* _aidl_return) override;
    ::ndk::ScopedAStatus clearLogicalAddress() override;
    ::ndk::ScopedAStatus enableAudioReturnChannel(int32_t portId, bool enable) override;
    ::ndk::ScopedAStatus getCecVersion(int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus getPhysicalAddress(int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus getVendorId(int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus sendMessage(const CecMessage& message,
                                     SendMessageResult* _aidl_return) override;
    ::ndk::ScopedAStatus setCallback(const std::shared_ptr<IHdmiCecCallback>& callback) override;
    ::ndk::ScopedAStatus setLanguage(const std::string& language) override;
    ::ndk::ScopedAStatus enableWakeupByOtp(bool value) override;
    ::ndk::ScopedAStatus enableCec(bool value) override;
    ::ndk::ScopedAStatus enableSystemCecControl(bool value) override;
    void closeCallback();

  private:
    static void* __threadLoop(void* data);
    void threadLoop();
    int initCecDevice();
    void handleCecMessage(unsigned char* msgBuf, int length);
    void handleHotplugEvent(bool connected);
    static void serviceDied(void* cookie);
    bool isTransferableInSleep(const CecMessage& message);

    std::shared_ptr<IHdmiCecCallback> mCallback;

    // CEC device file descriptor
    int mCecFd = -1;
    int mExitFd = -1;

    // CEC hardware info
    uint16_t mPhysicalAddress = 0xFFFF;
    int32_t mCecVersion = 0x05;  // CEC 1.4
    uint32_t mCecVendorId = 0x000c03;  // HDMI LLC vendor ID
    uint32_t mDeviceType = 4;  // CEC_DEVICE_PLAYBACK

    // CEC Option values
    bool mOptionWakeUp = false;
    bool mOptionEnableCec = true;
    bool mOptionSystemCecControl = true;
    int mOptionLanguage = 0;

    // Thread management
    bool mCecThreadRun = true;
    pthread_t mThreadId = 0;
    pthread_mutex_t mOptionsLock;

    ::ndk::ScopedAIBinder_DeathRecipient mDeathRecipient;
};
}  // namespace implementation
}  // namespace cec
}  // namespace hdmi
}  // namespace tv
}  // namespace hardware
}  // namespace android
