/*
 *  Copyright 2017 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include <limits>

#import <Foundation/Foundation.h>
#import <OCMock/OCMock.h>
#import <XCTest/XCTest.h>

#include "test/gtest.h"

#include "sdk/objc/native/src/objc_video_encoder_factory.h"

#include "api/environment/environment_factory.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_encoder.h"
#import "base/RTCVideoEncoder.h"
#import "base/RTCVideoEncoderFactory.h"
#import "base/RTCVideoFrameBuffer.h"
#import "components/video_frame_buffer/RTCCVPixelBuffer.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "sdk/objc/native/src/objc_frame_buffer.h"

id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)> CreateEncoderFactoryReturning(
    int return_code) {
  id encoderMock = OCMProtocolMock(@protocol(RTC_OBJC_TYPE(RTCVideoEncoder)));
  OCMStub([encoderMock startEncodeWithSettings:[OCMArg any] numberOfCores:1])
      .andReturn(return_code);
  OCMStub([encoderMock encode:[OCMArg any]
              codecSpecificInfo:[OCMArg any]
                     frameTypes:[OCMArg any]])
      .andReturn(return_code);
  OCMStub([encoderMock releaseEncoder]).andReturn(return_code);
  OCMStub([encoderMock setBitrate:0 framerate:0]).andReturn(return_code);

  id encoderFactoryMock =
      OCMProtocolMock(@protocol(RTC_OBJC_TYPE(RTCVideoEncoderFactory)));
  RTC_OBJC_TYPE(RTCVideoCodecInfo) *supported =
      [[RTC_OBJC_TYPE(RTCVideoCodecInfo) alloc] initWithName:@"H264"
                                                  parameters:nil];
  OCMStub([encoderFactoryMock supportedCodecs]).andReturn(@[ supported ]);
  OCMStub([encoderFactoryMock implementations]).andReturn(@[ supported ]);
  OCMStub([encoderFactoryMock createEncoder:[OCMArg any]])
      .andReturn(encoderMock);
  return encoderFactoryMock;
}

id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)> CreateOKEncoderFactory() {
  return CreateEncoderFactoryReturning(WEBRTC_VIDEO_CODEC_OK);
}

id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)> CreateErrorEncoderFactory() {
  return CreateEncoderFactoryReturning(WEBRTC_VIDEO_CODEC_ERROR);
}

@interface RTCVideoEncoderFactoryFake
    : NSObject <RTC_OBJC_TYPE (RTCVideoEncoderFactory)>

- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithScalabilityMode:(NSString *)scalabilityMode;
- (instancetype)initWithScalabilityMode:(NSString *)scalabilityMode
                       isPowerEfficient:(bool)isPowerEfficient
    NS_DESIGNATED_INITIALIZER;
@end

@implementation RTCVideoEncoderFactoryFake {
  NSString *_scalabilityMode;
  bool _isPowerEfficient;
}

- (instancetype)initWithScalabilityMode:(NSString *)scalabilityMode {
  return [self initWithScalabilityMode:scalabilityMode isPowerEfficient:false];
}

- (instancetype)initWithScalabilityMode:(NSString *)scalabilityMode
                       isPowerEfficient:(bool)isPowerEfficient {
  self = [super init];
  if (self) {
    _scalabilityMode = scalabilityMode;
    _isPowerEfficient = isPowerEfficient;
  }
  return self;
}

- (nullable id<RTC_OBJC_TYPE(RTCVideoEncoder)>)createEncoder:
    (RTC_OBJC_TYPE(RTCVideoCodecInfo) *)info {
  return nil;
}

- (NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *)supportedCodecs {
  return @[];
}

- (RTC_OBJC_TYPE(RTCVideoEncoderCodecSupport) *)
    queryCodecSupport:(RTC_OBJC_TYPE(RTCVideoCodecInfo) *)info
      scalabilityMode:(nullable NSString *)scalabilityMode {
  if (_scalabilityMode ? [_scalabilityMode isEqualToString:scalabilityMode] :
                         scalabilityMode == nil) {
    return [[RTC_OBJC_TYPE(RTCVideoEncoderCodecSupport) alloc]
        initWithSupported:true
         isPowerEfficient:_isPowerEfficient];
  } else {
    return [[RTC_OBJC_TYPE(RTCVideoEncoderCodecSupport) alloc]
        initWithSupported:false];
  }
}

@end

@interface RTCVideoEncoderFake : NSObject <RTC_OBJC_TYPE (RTCVideoEncoder)>

@property(nonatomic, readonly) NSInteger resolutionAlignment;
@property(nonatomic, readonly) BOOL applyAlignmentToAllSimulcastLayers;
@property(nonatomic, readonly) BOOL supportsNativeHandle;

- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithResolutionAlignment:(NSInteger)alignment
                  applyToAllSimulcastLayers:(BOOL)apply
                       supportsNativeHandle:(BOOL)supportsNativeHandle
    NS_DESIGNATED_INITIALIZER;

@end

@implementation RTCVideoEncoderFake {
  NSInteger _resolutionAlignment;
  BOOL _applyAlignmentToAllSimulcastLayers;
  BOOL _supportsNativeHandle;
}

- (instancetype)initWithResolutionAlignment:(NSInteger)alignment
                  applyToAllSimulcastLayers:(BOOL)apply
                       supportsNativeHandle:(BOOL)supportsNativeHandle {
  self = [super init];
  if (self) {
    _resolutionAlignment = alignment;
    _applyAlignmentToAllSimulcastLayers = apply;
    _supportsNativeHandle = supportsNativeHandle;
  }
  return self;
}

- (void)setCallback:(nullable RTCVideoEncoderCallback)callback {
}

- (NSInteger)startEncodeWithSettings:
                 (RTC_OBJC_TYPE(RTCVideoEncoderSettings) *)settings
                       numberOfCores:(int)numberOfCores {
  return WEBRTC_VIDEO_CODEC_OK;
}

- (NSInteger)releaseEncoder {
  return WEBRTC_VIDEO_CODEC_OK;
}

- (NSInteger)encode:(RTC_OBJC_TYPE(RTCVideoFrame) *)frame
    codecSpecificInfo:(nullable id<RTC_OBJC_TYPE(RTCCodecSpecificInfo)>)info
           frameTypes:(NSArray<NSNumber *> *)frameTypes {
  return WEBRTC_VIDEO_CODEC_OK;
}

- (int)setBitrate:(uint32_t)bitrateKbit framerate:(uint32_t)framerate {
  return WEBRTC_VIDEO_CODEC_OK;
}

- (NSString *)implementationName {
  return @"FakeEncoder";
}

- (nullable RTC_OBJC_TYPE(RTCVideoEncoderQpThresholds) *)scalingSettings {
  return nil;
}

- (NSInteger)resolutionAlignment {
  return _resolutionAlignment;
}

- (BOOL)applyAlignmentToAllSimulcastLayers {
  return _applyAlignmentToAllSimulcastLayers;
}

- (BOOL)supportsNativeHandle {
  return _supportsNativeHandle;
}

@end

@interface RTCVideoEncoderWithHardwareFlagFake : RTCVideoEncoderFake

@property(nonatomic, readonly) BOOL isHardwareAccelerated;

- (instancetype)initWithResolutionAlignment:(NSInteger)alignment
                  applyToAllSimulcastLayers:(BOOL)apply
                       supportsNativeHandle:(BOOL)supportsNativeHandle
    NS_UNAVAILABLE;
- (instancetype)initWithResolutionAlignment:(NSInteger)alignment
                  applyToAllSimulcastLayers:(BOOL)apply
                       supportsNativeHandle:(BOOL)supportsNativeHandle
                      isHardwareAccelerated:(BOOL)isHardwareAccelerated
    NS_DESIGNATED_INITIALIZER;

@end

@implementation RTCVideoEncoderWithHardwareFlagFake {
  BOOL _isHardwareAccelerated;
}

- (instancetype)initWithResolutionAlignment:(NSInteger)alignment
                  applyToAllSimulcastLayers:(BOOL)apply
                       supportsNativeHandle:(BOOL)supportsNativeHandle
                      isHardwareAccelerated:(BOOL)isHardwareAccelerated {
  self = [super initWithResolutionAlignment:alignment
                  applyToAllSimulcastLayers:apply
                       supportsNativeHandle:supportsNativeHandle];
  if (self) {
    _isHardwareAccelerated = isHardwareAccelerated;
  }
  return self;
}

- (BOOL)isHardwareAccelerated {
  return _isHardwareAccelerated;
}

@end

id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)> CreateEncoderFactoryReturningEncoder(
    id<RTC_OBJC_TYPE(RTCVideoEncoder)> encoder) {
  id encoderFactoryMock =
      OCMProtocolMock(@protocol(RTC_OBJC_TYPE(RTCVideoEncoderFactory)));
  RTC_OBJC_TYPE(RTCVideoCodecInfo) *supported =
      [[RTC_OBJC_TYPE(RTCVideoCodecInfo) alloc] initWithName:@"H264"
                                                  parameters:nil];
  OCMStub([encoderFactoryMock supportedCodecs]).andReturn(@[ supported ]);
  OCMStub([encoderFactoryMock implementations]).andReturn(@[ supported ]);
  OCMStub([encoderFactoryMock createEncoder:[OCMArg any]]).andReturn(encoder);
  return encoderFactoryMock;
}

std::unique_ptr<webrtc::VideoEncoder> GetObjCEncoder(
    id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)> factory) {
  webrtc::ObjCVideoEncoderFactory encoder_factory(factory);
  webrtc::SdpVideoFormat format("H264");
  return encoder_factory.Create(webrtc::CreateEnvironment(), format);
}

#pragma mark -

@interface ObjCVideoEncoderFactoryTests : XCTestCase
@end

@implementation ObjCVideoEncoderFactoryTests

- (void)testInitEncodeReturnsOKOnSuccess {
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateOKEncoderFactory());

  auto *settings = new webrtc::VideoCodec();
  const webrtc::VideoEncoder::Capabilities kCapabilities(false);
  EXPECT_EQ(encoder->InitEncode(
                settings, webrtc::VideoEncoder::Settings(kCapabilities, 1, 0)),
            WEBRTC_VIDEO_CODEC_OK);
}

- (void)testInitEncodeReturnsErrorOnFail {
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateErrorEncoderFactory());

  auto *settings = new webrtc::VideoCodec();
  const webrtc::VideoEncoder::Capabilities kCapabilities(false);
  EXPECT_EQ(encoder->InitEncode(
                settings, webrtc::VideoEncoder::Settings(kCapabilities, 1, 0)),
            WEBRTC_VIDEO_CODEC_ERROR);
}

- (void)testEncodeReturnsOKOnSuccess {
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateOKEncoderFactory());

  CVPixelBufferRef pixel_buffer;
  CVPixelBufferCreate(kCFAllocatorDefault,
                      640,
                      480,
                      kCVPixelFormatType_32ARGB,
                      nil,
                      &pixel_buffer);
  webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buffer =
      webrtc::make_ref_counted<webrtc::ObjCFrameBuffer>([[RTC_OBJC_TYPE(
          RTCCVPixelBuffer) alloc] initWithPixelBuffer:pixel_buffer]);
  webrtc::VideoFrame frame = webrtc::VideoFrame::Builder()
                                 .set_video_frame_buffer(buffer)
                                 .set_rotation(webrtc::kVideoRotation_0)
                                 .set_timestamp_us(0)
                                 .build();
  std::vector<webrtc::VideoFrameType> frame_types;

  EXPECT_EQ(encoder->Encode(frame, &frame_types), WEBRTC_VIDEO_CODEC_OK);
}

- (void)testEncodeReturnsErrorOnFail {
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateErrorEncoderFactory());

  CVPixelBufferRef pixel_buffer;
  CVPixelBufferCreate(kCFAllocatorDefault,
                      640,
                      480,
                      kCVPixelFormatType_32ARGB,
                      nil,
                      &pixel_buffer);
  webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buffer =
      webrtc::make_ref_counted<webrtc::ObjCFrameBuffer>([[RTC_OBJC_TYPE(
          RTCCVPixelBuffer) alloc] initWithPixelBuffer:pixel_buffer]);
  webrtc::VideoFrame frame = webrtc::VideoFrame::Builder()
                                 .set_video_frame_buffer(buffer)
                                 .set_rotation(webrtc::kVideoRotation_0)
                                 .set_timestamp_us(0)
                                 .build();
  std::vector<webrtc::VideoFrameType> frame_types;

  EXPECT_EQ(encoder->Encode(frame, &frame_types), WEBRTC_VIDEO_CODEC_ERROR);
}

- (void)testReleaseEncodeReturnsOKOnSuccess {
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateOKEncoderFactory());

  EXPECT_EQ(encoder->Release(), WEBRTC_VIDEO_CODEC_OK);
}

- (void)testReleaseEncodeReturnsErrorOnFail {
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateErrorEncoderFactory());

  EXPECT_EQ(encoder->Release(), WEBRTC_VIDEO_CODEC_ERROR);
}

- (void)testQueryCodecSupportDelegatesToObjcFactoryConvertsNulloptModeToNil {
  id fakeEncoderFactory =
      [[RTCVideoEncoderFactoryFake alloc] initWithScalabilityMode:nil];
  webrtc::SdpVideoFormat codec("VP8");
  webrtc::ObjCVideoEncoderFactory encoder_factory(fakeEncoderFactory);

  webrtc::VideoEncoderFactory::CodecSupport s =
      encoder_factory.QueryCodecSupport(codec, std::nullopt, std::nullopt);

  EXPECT_TRUE(s.is_supported);
}

- (void)testQueryCodecSupportDelegatesToObjcFactoryMayReturnUnsupported {
  id fakeEncoderFactory =
      [[RTCVideoEncoderFactoryFake alloc] initWithScalabilityMode:@"L1T2"];
  webrtc::SdpVideoFormat codec("VP8");
  webrtc::ObjCVideoEncoderFactory encoder_factory(fakeEncoderFactory);

  EXPECT_FALSE(encoder_factory.QueryCodecSupport(codec, "S2T1", std::nullopt)
                   .is_supported);
}

- (void)testQueryCodecSupportDelegatesToObjcFactoryIncludesPowerEfficientFlag {
  id fakeEncoderFactory =
      [[RTCVideoEncoderFactoryFake alloc] initWithScalabilityMode:@"L1T2"
                                                 isPowerEfficient:true];
  webrtc::SdpVideoFormat codec("VP8");
  webrtc::ObjCVideoEncoderFactory encoder_factory(fakeEncoderFactory);

  webrtc::VideoEncoderFactory::CodecSupport s =
      encoder_factory.QueryCodecSupport(codec, "L1T2", std::nullopt);
  EXPECT_TRUE(s.is_supported);
  EXPECT_TRUE(s.is_power_efficient);
}

- (void)testGetSupportedFormats {
  webrtc::ObjCVideoEncoderFactory encoder_factory(CreateOKEncoderFactory());
  std::vector<webrtc::SdpVideoFormat> supportedFormats =
      encoder_factory.GetSupportedFormats();
  EXPECT_EQ(supportedFormats.size(), 1u);
  EXPECT_EQ(supportedFormats[0].name, "H264");
}

- (void)testGetImplementations {
  webrtc::ObjCVideoEncoderFactory encoder_factory(CreateOKEncoderFactory());
  std::vector<webrtc::SdpVideoFormat> supportedFormats =
      encoder_factory.GetImplementations();
  EXPECT_EQ(supportedFormats.size(), 1u);
  EXPECT_EQ(supportedFormats[0].name, "H264");
}

- (void)testGetEncoderInfoForwardsPositiveResolutionAlignmentAndFlags {
  RTCVideoEncoderFake *objcEncoder =
      [[RTCVideoEncoderFake alloc] initWithResolutionAlignment:16
                                     applyToAllSimulcastLayers:YES
                                          supportsNativeHandle:NO];
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateEncoderFactoryReturningEncoder(objcEncoder));

  webrtc::VideoEncoder::EncoderInfo info = encoder->GetEncoderInfo();
  XCTAssertEqual(info.requested_resolution_alignment, 16u);
  XCTAssertTrue(info.apply_alignment_to_all_simulcast_layers);
  XCTAssertFalse(info.supports_native_handle);
}

- (void)testGetEncoderInfoClampsOverflowResolutionAlignment {
  if (sizeof(NSInteger) <= sizeof(uint32_t)) {
    return;
  }
  RTCVideoEncoderFake *objcEncoder =
      [[RTCVideoEncoderFake alloc] initWithResolutionAlignment:NSIntegerMax
                                     applyToAllSimulcastLayers:NO
                                          supportsNativeHandle:YES];
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateEncoderFactoryReturningEncoder(objcEncoder));

  webrtc::VideoEncoder::EncoderInfo info = encoder->GetEncoderInfo();
  XCTAssertEqual(info.requested_resolution_alignment,
                 std::numeric_limits<uint32_t>::max());
}

- (void)testGetEncoderInfoDefaultsNonPositiveResolutionAlignmentToOne {
  RTCVideoEncoderFake *zeroAlignmentEncoder =
      [[RTCVideoEncoderFake alloc] initWithResolutionAlignment:0
                                     applyToAllSimulcastLayers:NO
                                          supportsNativeHandle:YES];
  std::unique_ptr<webrtc::VideoEncoder> zeroEncoder = GetObjCEncoder(
      CreateEncoderFactoryReturningEncoder(zeroAlignmentEncoder));
  XCTAssertEqual(zeroEncoder->GetEncoderInfo().requested_resolution_alignment,
                 1u);

  RTCVideoEncoderFake *negativeAlignmentEncoder =
      [[RTCVideoEncoderFake alloc] initWithResolutionAlignment:-4
                                     applyToAllSimulcastLayers:NO
                                          supportsNativeHandle:YES];
  std::unique_ptr<webrtc::VideoEncoder> negativeEncoder = GetObjCEncoder(
      CreateEncoderFactoryReturningEncoder(negativeAlignmentEncoder));
  XCTAssertEqual(
      negativeEncoder->GetEncoderInfo().requested_resolution_alignment, 1u);
}

- (void)testGetEncoderInfoDefaultsIsHardwareAcceleratedToTrueWhenUnimplemented {
  RTCVideoEncoderFake *objcEncoder =
      [[RTCVideoEncoderFake alloc] initWithResolutionAlignment:1
                                     applyToAllSimulcastLayers:NO
                                          supportsNativeHandle:YES];
  XCTAssertFalse(
      [objcEncoder respondsToSelector:@selector(isHardwareAccelerated)]);
  std::unique_ptr<webrtc::VideoEncoder> encoder =
      GetObjCEncoder(CreateEncoderFactoryReturningEncoder(objcEncoder));

  XCTAssertTrue(encoder->GetEncoderInfo().is_hardware_accelerated);
}

- (void)testGetEncoderInfoForwardsIsHardwareAccelerated {
  RTCVideoEncoderWithHardwareFlagFake *softwareEncoder =
      [[RTCVideoEncoderWithHardwareFlagFake alloc]
          initWithResolutionAlignment:1
            applyToAllSimulcastLayers:NO
                 supportsNativeHandle:NO
                isHardwareAccelerated:NO];
  std::unique_ptr<webrtc::VideoEncoder> wrappedSoftware =
      GetObjCEncoder(CreateEncoderFactoryReturningEncoder(softwareEncoder));
  XCTAssertFalse(wrappedSoftware->GetEncoderInfo().is_hardware_accelerated);

  RTCVideoEncoderWithHardwareFlagFake *hardwareEncoder =
      [[RTCVideoEncoderWithHardwareFlagFake alloc]
          initWithResolutionAlignment:1
            applyToAllSimulcastLayers:NO
                 supportsNativeHandle:YES
                isHardwareAccelerated:YES];
  std::unique_ptr<webrtc::VideoEncoder> wrappedHardware =
      GetObjCEncoder(CreateEncoderFactoryReturningEncoder(hardwareEncoder));
  XCTAssertTrue(wrappedHardware->GetEncoderInfo().is_hardware_accelerated);
}

@end
