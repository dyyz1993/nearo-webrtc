/*
 *  Copyright 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#import <Foundation/Foundation.h>
#import <XCTest/XCTest.h>

#include <atomic>
#include <memory>

#include "test/gtest.h"
#ifdef __cplusplus
extern "C" {
#endif
#import <OCMock/OCMock.h>
#ifdef __cplusplus
}
#endif
#import "api/peerconnection/RTCPeerConnectionFactory+Native.h"
#import "api/peerconnection/RTCPeerConnectionFactoryBuilder+DefaultComponents.h"
#import "api/peerconnection/RTCPeerConnectionFactoryBuilder.h"

#include "api/audio/audio_device.h"
#include "api/audio/audio_processing.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/make_ref_counted.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"

#include "modules/audio_device/include/audio_device_default.h"
#include "rtc_base/checks.h"
#include "rtc_base/system/unused.h"
#include "rtc_base/thread.h"
#include "test/create_test_field_trials.h"

namespace {

struct AdmLifetime {
  std::atomic<bool> initialized{false};
  std::atomic<bool> destroyed{false};
  std::atomic<bool> destroyed_on_worker{false};
};

// Check the last release without opening hardware or relying on a DCHECK.
class ThreadCheckingAdm : public webrtc::webrtc_impl::AudioDeviceModuleDefault<
                              webrtc::AudioDeviceModule> {
 public:
  explicit ThreadCheckingAdm(const std::shared_ptr<AdmLifetime>& lifetime)
      : lifetime_(lifetime) {
    RTC_CHECK(lifetime_ != nullptr);
  }

  int32_t Init() override {
    webrtc::Thread* current = webrtc::Thread::Current();
    worker_.store(current, std::memory_order_release);
    lifetime_->initialized = current != nullptr;
    return 0;
  }

  ~ThreadCheckingAdm() override {
    webrtc::Thread* worker = worker_.load(std::memory_order_acquire);
    lifetime_->destroyed_on_worker =
        worker != nullptr && worker == webrtc::Thread::Current();
    lifetime_->destroyed = true;
  }

 private:
  const std::shared_ptr<AdmLifetime> lifetime_;
  std::atomic<webrtc::Thread*> worker_{nullptr};
};

}  // namespace

@interface RTCPeerConnectionFactoryBuilderTests : XCTestCase
@end

@implementation RTCPeerConnectionFactoryBuilderTests

- (void)testLastAudioDeviceReferenceReleasedOnWorker {
  auto lifetime = std::make_shared<AdmLifetime>();
  @autoreleasepool {
    RTC_OBJC_TYPE(RTCPeerConnectionFactoryBuilder)* builder =
        [RTC_OBJC_TYPE(RTCPeerConnectionFactoryBuilder) defaultBuilder];
    // Make the media engine release its reference before factory teardown
    // continues. This forces the ordering that otherwise depends on timing.
    [builder setFieldTrials:webrtc::CreateTestFieldTrialsPtr(
                                "WebRTC-SynchronousDestructors/Enabled/")];
    [builder setAudioDeviceModuleBuilder:^webrtc::scoped_refptr<
                 webrtc::AudioDeviceModule>(const webrtc::Environment& env) {
      return webrtc::make_ref_counted<ThreadCheckingAdm>(lifetime);
    }];
    RTC_OBJC_TYPE(RTCPeerConnectionFactory)* factory =
        [builder createPeerConnectionFactory];
    XCTAssertNotNil(factory);
  }
  XCTAssertTrue(lifetime->initialized.load());
  XCTAssertTrue(lifetime->destroyed.load());
  XCTAssertTrue(lifetime->destroyed_on_worker.load());
}

- (void)testBuilder {
  id factoryMock =
      OCMStrictClassMock([RTC_OBJC_TYPE(RTCPeerConnectionFactory) class]);
  OCMExpect([factoryMock alloc]).andReturn(factoryMock);
  webrtc::PeerConnectionFactoryDependencies default_deps;
  RTC_UNUSED([[[[factoryMock expect] andReturn:factoryMock]
      ignoringNonObjectArgs] initWithMediaAndDependencies:default_deps]);
  RTC_OBJC_TYPE(RTCPeerConnectionFactoryBuilder)* builder =
      [[RTC_OBJC_TYPE(RTCPeerConnectionFactoryBuilder) alloc] init];
  RTC_OBJC_TYPE(RTCPeerConnectionFactory)* peerConnectionFactory =
      [builder createPeerConnectionFactory];
  EXPECT_TRUE(peerConnectionFactory != nil);
  OCMVerifyAll(factoryMock);
}

- (void)testAudioDeviceModuleBuilder {
  id factoryMock =
      OCMStrictClassMock([RTC_OBJC_TYPE(RTCPeerConnectionFactory) class]);
  OCMExpect([factoryMock alloc]).andReturn(factoryMock);
  webrtc::PeerConnectionFactoryDependencies default_deps;
  RTC_UNUSED([[[[factoryMock expect] andReturn:factoryMock]
      ignoringNonObjectArgs] initWithMediaAndDependencies:default_deps]);
  RTC_OBJC_TYPE(RTCPeerConnectionFactoryBuilder)* builder =
      [RTC_OBJC_TYPE(RTCPeerConnectionFactoryBuilder) builder];
  __block int calledAdmBuilder = 0;
  [builder setAudioDeviceModuleBuilder:^(const webrtc::Environment& env) {
    calledAdmBuilder++;
    return webrtc::scoped_refptr<webrtc::AudioDeviceModule>(nullptr);
  }];
  RTC_OBJC_TYPE(RTCPeerConnectionFactory)* peerConnectionFactory =
      [builder createPeerConnectionFactory];
  EXPECT_TRUE(peerConnectionFactory != nil);
  EXPECT_EQ(calledAdmBuilder, 1);
  OCMVerifyAll(factoryMock);
}

- (void)testDefaultComponentsBuilder {
  id factoryMock =
      OCMStrictClassMock([RTC_OBJC_TYPE(RTCPeerConnectionFactory) class]);
  OCMExpect([factoryMock alloc]).andReturn(factoryMock);
  webrtc::PeerConnectionFactoryDependencies default_deps;
  RTC_UNUSED([[[[factoryMock expect] andReturn:factoryMock]
      ignoringNonObjectArgs] initWithMediaAndDependencies:default_deps]);
  RTC_OBJC_TYPE(RTCPeerConnectionFactoryBuilder)* builder =
      [RTC_OBJC_TYPE(RTCPeerConnectionFactoryBuilder) defaultBuilder];
  RTC_OBJC_TYPE(RTCPeerConnectionFactory)* peerConnectionFactory =
      [builder createPeerConnectionFactory];
  EXPECT_TRUE(peerConnectionFactory != nil);
  OCMVerifyAll(factoryMock);
}
@end
