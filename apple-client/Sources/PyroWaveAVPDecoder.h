#pragma once

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <simd/simd.h>

NS_ASSUME_NONNULL_BEGIN

typedef struct PyroWaveQuadVertexUniforms {
    simd_float4x4 mvp;
    simd_float4 tangents; // (tanL, tanR, tanT, tanB)
} PyroWaveQuadVertexUniforms;

typedef struct PyroWaveFoveaRect {
    uint32_t fx;
    uint32_t fy;
    uint32_t fw;
    uint32_t fh;
    uint32_t feather;
    uint32_t eyeWidth;
    uint32_t eyeHeight;
    uint32_t hasFrame;
    float tanLeft;
    float tanRight;
    float tanTop;
    float tanBottom;
    float srcTan;
    uint32_t frameFlags;
    float frameQuatW;
    float frameQuatX;
    float frameQuatY;
    float frameQuatZ;
    float curQuatW;
    float curQuatX;
    float curQuatY;
    float curQuatZ;
    float pad1;
    float pad2;
} PyroWaveFoveaRect;

@interface PyroWaveAVPDecoder : NSObject

@property (nonatomic, readonly) uint32_t width;
@property (nonatomic, readonly) uint32_t height;
@property (nonatomic, readonly, nullable) id<MTLTexture> periphY;
@property (nonatomic, readonly, nullable) id<MTLTexture> periphCb;
@property (nonatomic, readonly, nullable) id<MTLTexture> periphCr;
@property (nonatomic, readonly, nullable) id<MTLTexture> foveaY;
@property (nonatomic, readonly, nullable) id<MTLTexture> foveaUV;
@property (nonatomic, readonly, nullable) id<MTLTexture> foveaRGBA;
@property (nonatomic, readonly) PyroWaveFoveaRect lastFoveaRect;
@property (nonatomic, readonly) uint32_t lastFoveaAvgY;
@property (nonatomic, readonly) uint32_t lastPeriphAvgY;
@property (nonatomic, readonly) uint32_t lastPushOk;
@property (nonatomic, readonly) uint32_t lastPushErr;
@property (nonatomic, readonly) BOOL lastIsReady;

- (nullable instancetype)initWithDevice:(id<MTLDevice>)device
                                  width:(uint32_t)width
                                 height:(uint32_t)height
                                  error:(NSError * _Nullable * _Nullable)error;

/// Parses a PYRW v2 hybrid frame, decodes the peripheral wavelet stream on `commandBuffer`
/// into `periphY/Cb/Cr`, and uploads the RAW NV12 fovea patch into `foveaY/UV`.
- (BOOL)decodeFrameData:(NSData *)frameData
          commandBuffer:(id<MTLCommandBuffer>)commandBuffer;

@end

NS_ASSUME_NONNULL_END
