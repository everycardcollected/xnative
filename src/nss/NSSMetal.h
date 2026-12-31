// Changed for xnative in December 2026 (settings added). From https://github.com/MaximKotliar/nss-metal, commit 912dcc17, Apache License 2.0 (LICENSE, NOTICE).
// NSSMetal: Arm Neural Super Sampling v1 (NSS) as a Metal temporal upscaler.
// Create one upscaler per size and quality so that setup only times the kernels once.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, NSSQuality) {
    /// Half-resolution network, bilinear history. Saves little over mid; prefer fast.
    NSSQualityLow = 0,
    /// Half-resolution network, Catmull-Rom history. About the GPU cost of MetalFX; the usual choice.
    NSSQualityMid = 1,
    /// Full-resolution network, 9-tap filter. About 3x the cost of mid.
    NSSQualityHigh = 2,
    /// Quarter-resolution network (mid's weights), Catmull-Rom history. Cheapest: about 0.6x mid's GPU time; as good as mid
    /// in motion, fine static detail at MetalFX's level.
    NSSQualityFast = 3,
};

@interface NSSUpscalerDescriptor : NSObject
/// Render size: the region at the top-left of the input textures that holds the frame.
@property (nonatomic) NSUInteger inputWidth, inputHeight;
@property (nonatomic) NSUInteger outputWidth, outputHeight;
@property (nonatomic) NSSQuality quality;   // default NSSQualityMid
/// Folder with nss.metallib and Arm's weights, prepared by tools/nss_data.sh.
@property (nonatomic, copy, nullable) NSURL *resourceDirectory;
/// The NSS kernels, if you build them into your own library. Default: resourceDirectory/nss.metallib.
@property (nonatomic, strong, nullable) id<MTLLibrary> library;
/// View-space depth: near and far planes and vertical field of view (radians). NSS uses them to compare depths;
/// rough values work. Defaults 0.1, 1000, 1.0.
@property (nonatomic) float zNear, zFar, verticalFieldOfView;
@end

@interface NSSUpscaler : NSObject
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(NSSUpscalerDescriptor *)descriptor
                                  error:(NSError *_Nullable *_Nullable)error NS_DESIGNATED_INITIALIZER;
- (instancetype)init NS_UNAVAILABLE;

@property (nonatomic, readonly) NSUInteger inputWidth, inputHeight, outputWidth, outputHeight;
@property (nonatomic, readonly) NSSQuality quality;
/// Size of the network's input (half the render size for low and mid, rounded up to 8).
@property (nonatomic, readonly) NSUInteger networkWidth, networkHeight;

// Per-frame inputs, as for MTLFXTemporalScaler.
/// Linear HDR (or SDR) color at render size. Any float or unorm format readable by a shader.
@property (nonatomic, strong, nullable) id<MTLTexture> colorTexture;
/// Depth at render size: a depth format (Depth32Float, Depth32Float_Stencil8, …) or a float color format.
@property (nonatomic, strong, nullable) id<MTLTexture> depthTexture;
/// Motion at render size, RG: texel * motionVectorScale = (previous - current) position in input pixels.
@property (nonatomic, strong, nullable) id<MTLTexture> motionTexture;
/// Output at output size; needs MTLTextureUsageShaderWrite.
@property (nonatomic, strong, nullable) id<MTLTexture> outputTexture;
/// The sub-pixel jitter of this frame's projection, in input pixels, with MetalFX's sign.
@property (nonatomic) float jitterOffsetX, jitterOffsetY;
/// Scales motion texels to input pixels (for UV-space motion: the render size).
@property (nonatomic) float motionVectorScaleX, motionVectorScaleY;
@property (nonatomic) float preExposure;     // default 1
@property (nonatomic, getter=isDepthReversed) BOOL depthReversed;
/// Discard history (camera cut, first frame after a pause). Cleared by the next encode.
@property (nonatomic) BOOL reset;
/// Estimate exposure from the colour instead of using preExposure.
@property (nonatomic) BOOL autoExposure;
/// The factor a finished picture used last; read by the processor, for the log only.
@property (nonatomic, readonly) float exposureNow;

/// The queue keeps the game's textures resident. NSS adds a residency set for its own resources.
- (void)encodeToMTL4CommandBuffer:(id<MTL4CommandBuffer>)commandBuffer fence:(nullable id<MTLFence>)fence
    API_AVAILABLE(macos(26.0), ios(26.0));

/// Set the log handler before creating upscalers.
+ (void)setLogHandler:(nullable void (^)(NSString *message))handler;
@end

NS_ASSUME_NONNULL_END
