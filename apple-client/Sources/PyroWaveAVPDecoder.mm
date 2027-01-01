#import "PyroWaveAVPDecoder.h"
#include "pyrowave_metal.h"

#include <cstring>
#include <vector>

static constexpr uint32_t kPyroWaveFrameMagic = 0x57525950u;   // "PYRW" (v2)
static constexpr uint32_t kPyroWaveFrameMagicV3 = 0x58525950u; // "PYRX" (v3 with auto-sync width/height)
static constexpr uint32_t kPyroWaveFlagFoveaRGB8 = 2u;
static constexpr uint32_t kPyroWaveFlagHasPoseQuat = 8u;

@implementation PyroWaveAVPDecoder {
    id<MTLDevice> _mtlDevice;
    pyrowave_device _pwDevice;
    pyrowave_decoder _pwDecoder;
    uint32_t _foveaTexW;
    uint32_t _foveaTexH;
    std::vector<uint8_t> _foveaRgbaScratch;
}

- (nullable instancetype)initWithDevice:(id<MTLDevice>)device
                                  width:(uint32_t)width
                                 height:(uint32_t)height
                                  error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;

    _mtlDevice = device;
    _width = width & ~1u;
    _height = height & ~1u;
    _pwDevice = nullptr;
    _pwDecoder = nullptr;
    _foveaTexW = 0;
    _foveaTexH = 0;

    _lastFoveaRect = PyroWaveFoveaRect{0, 0, 0, 0, 0, _width, _height, 0, 1.0f, 1.0f, 1.0f, 1.0f, 1.428148f, 0, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0, 0};

    pyrowave_device_create_info devInfo{};
    devInfo.mtl_device = (__bridge void *)device;
    pyrowave_result res = pyrowave_device_create(&devInfo, &_pwDevice);
    if (res != PYROWAVE_SUCCESS || !_pwDevice) {
        if (error) {
            *error = [NSError errorWithDomain:@"PyroWaveAVP"
                                         code:res
                                     userInfo:@{NSLocalizedDescriptionKey:
                                                    [NSString stringWithFormat:@"pyrowave_device_create failed: %s",
                                                     pyrowave_result_to_string(res)]}];
        }
        return nil;
    }

    pyrowave_decoder_create_info decInfo{};
    decInfo.device = _pwDevice;
    decInfo.width = (int)_width;
    decInfo.height = (int)_height;
    decInfo.chroma = PYROWAVE_CHROMA_SUBSAMPLING_420;
    res = pyrowave_decoder_create(&decInfo, &_pwDecoder);
    if (res != PYROWAVE_SUCCESS || !_pwDecoder) {
        pyrowave_device_destroy(_pwDevice);
        _pwDevice = nullptr;
        if (error) {
            *error = [NSError errorWithDomain:@"PyroWaveAVP"
                                         code:res
                                     userInfo:@{NSLocalizedDescriptionKey:
                                                    [NSString stringWithFormat:@"pyrowave_decoder_create failed: %s",
                                                     pyrowave_result_to_string(res)]}];
        }
        return nil;
    }

    // Peripheral decode output planes (written by PyroWave Metal compute shaders, read by composite fragment shader)
    MTLTextureDescriptor *yDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                     width:_width
                                                                                    height:_height
                                                                                 mipmapped:NO];
    yDesc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    yDesc.storageMode = MTLStorageModeShared;
    _periphY = [device newTextureWithDescriptor:yDesc];

    MTLTextureDescriptor *cDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                     width:_width / 2
                                                                                    height:_height / 2
                                                                                 mipmapped:NO];
    cDesc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    cDesc.storageMode = MTLStorageModePrivate;
    _periphCb = [device newTextureWithDescriptor:cDesc];
    _periphCr = [device newTextureWithDescriptor:cDesc];

    // Pre-allocate default 384x384 fovea textures (reallocated dynamically if fw/fh changes)
    [self ensureFoveaTexturesWidth:384 height:384];
    return self;
}

- (void)dealloc {
    if (_pwDecoder) {
        pyrowave_decoder_destroy(_pwDecoder);
        _pwDecoder = nullptr;
    }
    if (_pwDevice) {
        pyrowave_device_destroy(_pwDevice);
        _pwDevice = nullptr;
    }
}

- (void)ensureFoveaTexturesWidth:(uint32_t)fw height:(uint32_t)fh {
    if (fw < 2 || fh < 2) return;
    if (_foveaTexW == fw && _foveaTexH == fh && _foveaY && _foveaUV && _foveaRGBA) return;

    MTLTextureDescriptor *fyDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                      width:fw
                                                                                     height:fh
                                                                                  mipmapped:NO];
    fyDesc.usage = MTLTextureUsageShaderRead;
    fyDesc.storageMode = MTLStorageModeShared;
    _foveaY = [_mtlDevice newTextureWithDescriptor:fyDesc];

    MTLTextureDescriptor *fuvDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                       width:fw / 2
                                                                                      height:fh / 2
                                                                                   mipmapped:NO];
    fuvDesc.usage = MTLTextureUsageShaderRead;
    fuvDesc.storageMode = MTLStorageModeShared;
    _foveaUV = [_mtlDevice newTextureWithDescriptor:fuvDesc];

    MTLTextureDescriptor *frgbaDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         width:fw
                                                                                        height:fh
                                                                                     mipmapped:NO];
    frgbaDesc.usage = MTLTextureUsageShaderRead;
    frgbaDesc.storageMode = MTLStorageModeShared;
    _foveaRGBA = [_mtlDevice newTextureWithDescriptor:frgbaDesc];

    _foveaTexW = fw;
    _foveaTexH = fh;
}

- (BOOL)recreateDecoderWidth:(uint32_t)newW height:(uint32_t)newH {
    uint32_t w = newW & ~1u;
    uint32_t h = newH & ~1u;
    if (w < 256 || h < 256 || w > 5120 || h > 5120) return NO;
    if (w == _width && h == _height && _pwDecoder && _periphY && _periphCb && _periphCr) return YES;

    if (_pwDecoder) {
        pyrowave_decoder_destroy(_pwDecoder);
        _pwDecoder = nullptr;
    }

    pyrowave_decoder_create_info decInfo{};
    decInfo.device = _pwDevice;
    decInfo.width = (int)w;
    decInfo.height = (int)h;
    decInfo.chroma = PYROWAVE_CHROMA_SUBSAMPLING_420;
    if (pyrowave_decoder_create(&decInfo, &_pwDecoder) != PYROWAVE_SUCCESS || !_pwDecoder) {
        return NO;
    }

    MTLTextureDescriptor *yDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                     width:w
                                                                                    height:h
                                                                                 mipmapped:NO];
    yDesc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    yDesc.storageMode = MTLStorageModeShared;
    _periphY = [_mtlDevice newTextureWithDescriptor:yDesc];

    MTLTextureDescriptor *cDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                     width:w / 2
                                                                                    height:h / 2
                                                                                 mipmapped:NO];
    cDesc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    cDesc.storageMode = MTLStorageModePrivate;
    _periphCb = [_mtlDevice newTextureWithDescriptor:cDesc];
    _periphCr = [_mtlDevice newTextureWithDescriptor:cDesc];

    _width = w;
    _height = h;
    return (_periphY != nil && _periphCb != nil && _periphCr != nil);
}

- (BOOL)decodeFrameData:(NSData *)frameData
          commandBuffer:(id<MTLCommandBuffer>)commandBuffer {
    const uint8_t *wire = (const uint8_t *)frameData.bytes;
    const size_t wireSize = frameData.length;
    if (!wire || wireSize < sizeof(uint32_t) * 2) return NO;

    uint32_t magic = 0;
    uint32_t pktCount = 0;
    size_t off = 0;
    std::memcpy(&magic, wire, sizeof(magic));
    off += sizeof(magic);

    if (magic == kPyroWaveFrameMagicV3) {
        if (wireSize < sizeof(uint32_t) * 2 + sizeof(uint16_t) * 2) return NO;
        uint16_t hdrW = 0, hdrH = 0;
        std::memcpy(&hdrW, wire + off, sizeof(hdrW));
        off += sizeof(hdrW);
        std::memcpy(&hdrH, wire + off, sizeof(hdrH));
        off += sizeof(hdrH);
        std::memcpy(&pktCount, wire + off, sizeof(pktCount));
        off += sizeof(pktCount);
        if (hdrW != _width || hdrH != _height) {
            if (![self recreateDecoderWidth:hdrW height:hdrH]) return NO;
        }
    } else if (magic == kPyroWaveFrameMagic) {
        std::memcpy(&pktCount, wire + off, sizeof(pktCount));
        off += sizeof(pktCount);
    } else {
        return NO;
    }
    if (pktCount == 0 || pktCount > 8192) return NO;

    pyrowave_decoder_clear(_pwDecoder);

    uint32_t pushOk = 0;
    uint32_t pushErr = 0;
    bool pktWalkComplete = true;
    for (uint32_t i = 0; i < pktCount; ++i) {
        if (off + sizeof(uint16_t) > wireSize) {
            pktWalkComplete = false;
            break;
        }
        uint16_t psz = 0;
        std::memcpy(&psz, wire + off, sizeof(psz));
        off += sizeof(psz);
        if (psz == 0 || off + psz > wireSize) {
            pktWalkComplete = false;
            break;
        }
        if (pyrowave_decoder_push_packet(_pwDecoder, wire + off, psz) == PYROWAVE_SUCCESS)
            pushOk++;
        else
            pushErr++;
        off += psz;
    }
    if (pushOk == 0) return NO;
    _lastPushOk = pushOk;
    _lastPushErr = pushErr;
    _lastIsReady = pyrowave_decoder_decode_is_ready(_pwDecoder, true) ? YES : NO;

    // Sample previous decoded peripheral Y center row (unified memory on M2)
    uint8_t rowBuf[256] = {};
    if (_periphY && _width >= 256) {
        [_periphY getBytes:rowBuf bytesPerRow:256 fromRegion:MTLRegionMake2D(_width / 2 - 128, _height / 2, 256, 1) mipmapLevel:0];
        uint32_t s = 0;
        for (int i = 0; i < 256; ++i) s += rowBuf[i];
        _lastPeriphAvgY = s / 256;
    }

    pyrowave_gpu_buffers bufs{};
    bufs.planes[0] = (__bridge void *)_periphY;
    bufs.planes[1] = (__bridge void *)_periphCb;
    bufs.planes[2] = (__bridge void *)_periphCr;

    pyrowave_result res = pyrowave_decoder_decode_gpu_buffer(
        _pwDecoder, (__bridge void *)commandBuffer, &bufs);
    if (res != PYROWAVE_SUCCESS) return NO;

    PyroWaveFoveaRect rect{};
    rect.eyeWidth = _width;
    rect.eyeHeight = _height;
    rect.hasFrame = 1;
    rect.srcTan = 1.428148f;
    rect.frameQuatW = 1.0f;
    rect.curQuatW = 1.0f;

    if (pktWalkComplete && off + sizeof(uint16_t) * 6 <= wireSize) {
        uint16_t fhdr[6] = {};
        std::memcpy(fhdr, wire + off, sizeof(fhdr));
        off += sizeof(fhdr);

        uint32_t fx = fhdr[0], fy = fhdr[1], fw = fhdr[2], fh = fhdr[3], feather = fhdr[4], fflags = fhdr[5];
        rect.frameFlags = fflags;
        const bool isRgb444 = (fflags & kPyroWaveFlagFoveaRGB8) != 0u;
        size_t foveaTotalBytes = 0;

        if (isRgb444) {
            size_t pixelCount = size_t(fw) * fh;
            size_t foveaRgbBytes = pixelCount * 3;
            if (fw >= 2 && fh >= 2 &&
                fx + fw <= _width && fy + fh <= _height &&
                off + foveaRgbBytes <= wireSize) {
                [self ensureFoveaTexturesWidth:fw height:fh];

                _foveaRgbaScratch.resize(pixelCount * 4);
                const uint8_t *src = wire + off;
                uint8_t *dst = _foveaRgbaScratch.data();
                uint64_t ySum = 0;
                uint32_t yCnt = 0;
                for (size_t i = 0; i < pixelCount; ++i) {
                    uint8_t r = src[i * 3 + 0];
                    uint8_t g = src[i * 3 + 1];
                    uint8_t b = src[i * 3 + 2];
                    dst[i * 4 + 0] = r;
                    dst[i * 4 + 1] = g;
                    dst[i * 4 + 2] = b;
                    dst[i * 4 + 3] = 255;
                    if ((i & 63) == 0) {
                        ySum += (uint32_t(r) * 54u + uint32_t(g) * 183u + uint32_t(b) * 18u) >> 8;
                        yCnt++;
                    }
                }

                [_foveaRGBA replaceRegion:MTLRegionMake2D(0, 0, fw, fh)
                              mipmapLevel:0
                                withBytes:_foveaRgbaScratch.data()
                              bytesPerRow:fw * 4];

                _lastFoveaAvgY = yCnt > 0 ? (uint32_t)(ySum / yCnt) : 0;
                rect.fx = fx;
                rect.fy = fy;
                rect.fw = fw;
                rect.fh = fh;
                rect.feather = feather;
                foveaTotalBytes = foveaRgbBytes;
            }
        } else {
            size_t foveaYBytes = size_t(fw) * fh;
            size_t foveaUVBytes = foveaYBytes / 2;

            if (fw >= 2 && fh >= 2 &&
                fx + fw <= _width && fy + fh <= _height &&
                off + foveaYBytes + foveaUVBytes <= wireSize) {
                [self ensureFoveaTexturesWidth:fw height:fh];

                [_foveaY replaceRegion:MTLRegionMake2D(0, 0, fw, fh)
                           mipmapLevel:0
                             withBytes:wire + off
                           bytesPerRow:fw];

                [_foveaUV replaceRegion:MTLRegionMake2D(0, 0, fw / 2, fh / 2)
                            mipmapLevel:0
                              withBytes:wire + off + foveaYBytes
                            bytesPerRow:fw];

                uint64_t ySum = 0;
                uint32_t yCnt = 0;
                const uint8_t *fyPtr = wire + off;
                for (size_t i = 0; i < foveaYBytes; i += 64) {
                    ySum += fyPtr[i];
                    yCnt++;
                }
                _lastFoveaAvgY = yCnt > 0 ? (uint32_t)(ySum / yCnt) : 0;

                rect.fx = fx;
                rect.fy = fy;
                rect.fw = fw;
                rect.fh = fh;
                rect.feather = feather;
                foveaTotalBytes = foveaYBytes + foveaUVBytes;
            }
        }

        off += foveaTotalBytes;
        if ((fflags & kPyroWaveFlagHasPoseQuat) != 0u && off + sizeof(float) * 4 <= wireSize) {
            float pq[4] = {1.0f, 0.0f, 0.0f, 0.0f};
            std::memcpy(pq, wire + off, sizeof(pq));
            rect.frameQuatW = pq[0];
            rect.frameQuatX = pq[1];
            rect.frameQuatY = pq[2];
            rect.frameQuatZ = pq[3];
        } else {
            rect.frameFlags &= ~kPyroWaveFlagHasPoseQuat;
        }
    }

    _lastFoveaRect = rect;
    return YES;
}

@end
