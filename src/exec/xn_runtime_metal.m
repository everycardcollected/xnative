// xn_runtime_metal.m: Metal text -> a library's bytes with nothing but the system (no Xcode, no Metal tools): XNATIVE_METAL_TOOLS=0, compile/metal.c.
// The system's own compiler takes the text (newLibraryWithSource). It gives an object, not a file, so the function goes into a binary archive, whose file also holds the function's
// library in the form that is kept on disk and loaded like any other. An archive takes whole pipelines: a compute function is one; a mesh or vertex function draws depth only; a pixel function
// needs a partner that writes what it reads, made here from its input structure.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "xn_runtime_metal.h"
#include <unistd.h>

static uint32_t big(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
// The library of the one function in an archive's file: a list of parts by processor, the first bytes of each say what it is.
NSData *xnArchiveLibrary(NSData *file) {
  const uint8_t *b = file.bytes; const size_t n = file.length;
  if (n < 8 || big(b) != 0xcbfebabeu) return nil;
  NSData *found = nil;
  for (uint32_t i = 0, k = big(b + 4); i < k && 28ul + 20ul * i <= n; i++) {
    const uint8_t *r = b + 8 + 20 * i; const size_t at = big(r + 8), len = big(r + 12);
    if (at > n || len > n - at || len < 88 || memcmp(b + at, "MTLB", 4)) continue;
    if (found) return nil;   // one function was put in, so one library must be there
    found = [file subdataWithRange:NSMakeRange(at, len)];
  }
  return found;
}
// A vertex function that writes every field the pixel function reads. The fields come from our own translator (compile.c, emit2.c): "TYPE NAME [[user(X), ...]];" one to a line.
NSString *xnPixelPartner(NSString *text) {
  NSRange end = [text rangeOfString:@"[[stage_in]]"]; NSMutableString *s = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\nstruct V {\nfloat4 pos_ [[position]];\n"];
  if (end.location != NSNotFound) {
    NSRange open = [text rangeOfString:@"[[fragment]]" options:NSBackwardsSearch range:NSMakeRange(0, end.location)]; if (open.location == NSNotFound) open = [text rangeOfString:@"fragment " options:NSBackwardsSearch range:NSMakeRange(0, end.location)];
    NSRange from = [text rangeOfString:@"struct In {" options:NSBackwardsSearch range:NSMakeRange(0, open.location == NSNotFound ? end.location : open.location)]; if (from.location == NSNotFound) return nil;
    NSRange to = [text rangeOfString:@"};" options:0 range:NSMakeRange(from.location, text.length - from.location)]; if (to.location == NSNotFound) return nil;
    for (NSString *line in [[text substringWithRange:NSMakeRange(from.location, to.location - from.location)] componentsSeparatedByString:@"\n"]) if ([line containsString:@"user("]) [s appendFormat:@"%@\n", line];
  }
  [s appendString:@"};\nvertex V partner(uint i [[vertex_id]]) { V v = {}; v.pos_ = float4(float(i)); return v; }\n"];
  return s;
}
int xnRuntimeMetal(const char *text, size_t n, int fast_math, int preserve_inv, uint8_t **out, size_t *bytes, char why[160]) { @autoreleasepool {
  static id<MTLDevice> d; static dispatch_once_t once; dispatch_once(&once, ^{ d = MTLCreateSystemDefaultDevice(); });
  NSError *e = nil; const char *step = "no Metal device"; NSData *lib = nil; NSString *path = nil;
  NSString *t = [[NSString alloc] initWithBytes:text length:n encoding:NSUTF8StringEncoding];
  MTLCompileOptions *o = [MTLCompileOptions new];   // as metal_options() (compile/metal.c) gives them to the tool
  o.languageVersion = MTLLanguageVersion4_0; o.mathMode = fast_math ? MTLMathModeRelaxed : MTLMathModeSafe; o.preserveInvariance = preserve_inv != 0;
  o.optimizationLevel = n >= 1u << 20 ? MTLLibraryOptimizationLevelSize : MTLLibraryOptimizationLevelDefault;
  if (d && t) do {
    step = "compile"; id<MTLLibrary> l = [d newLibraryWithSource:t options:o error:&e]; if (!l) break;
    step = "one function"; if (l.functionNames.count != 1) break;
    id<MTLFunction> f = [l newFunctionWithName:l.functionNames[0]]; if (!f) break;
    id<MTLBinaryArchive> a = [d newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&e]; BOOL ok = NO; step = "pipeline";
    if (f.functionType == MTLFunctionTypeKernel) {
      MTLComputePipelineDescriptor *q = [MTLComputePipelineDescriptor new]; q.computeFunction = f; ok = [a addComputePipelineFunctionsWithDescriptor:q error:&e];
    } else if (f.functionType == MTLFunctionTypeMesh) {
      MTLMeshRenderPipelineDescriptor *q = [MTLMeshRenderPipelineDescriptor new]; q.meshFunction = f; q.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; ok = [a addMeshRenderPipelineFunctionsWithDescriptor:q error:&e];
    } else if (f.functionType == MTLFunctionTypeVertex) {
      MTLRenderPipelineDescriptor *q = [MTLRenderPipelineDescriptor new]; q.vertexFunction = f; q.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; ok = [a addRenderPipelineFunctionsWithDescriptor:q error:&e];
    } else if (f.functionType == MTLFunctionTypeFragment) {   // the file then holds two libraries in one: the pixel function is told apart below
      step = "partner"; NSString *p = xnPixelPartner(t); id<MTLLibrary> v = p ? [d newLibraryWithSource:p options:nil error:&e] : nil; if (!v) break;
      MTLRenderPipelineDescriptor *q = [MTLRenderPipelineDescriptor new]; q.vertexFunction = [v newFunctionWithName:@"partner"]; q.fragmentFunction = f; q.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
      step = "pipeline"; ok = [a addRenderPipelineFunctionsWithDescriptor:q error:&e];
    }
    if (!ok) break;
    step = "archive"; path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSUUID UUID].UUIDString];
    if (![a serializeToURL:[NSURL fileURLWithPath:path] error:&e]) break;
    lib = xnArchiveLibrary([NSData dataWithContentsOfFile:path]);
  } while (0);
  if (path) unlink(path.fileSystemRepresentation);
  if (!lib) { if (why) { snprintf(why, 160, "system compiler, %s: %.110s", step, e.localizedDescription.UTF8String ?: "failed"); for (char *q = why; *q; q++) if (*q == '\n') *q = ' '; } return 0; }
  uint8_t *b = malloc(lib.length); if (!b) return 0;
  memcpy(b, lib.bytes, lib.length); *out = b; *bytes = lib.length; return 1;
} }
