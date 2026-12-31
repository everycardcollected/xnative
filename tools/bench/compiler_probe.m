// Can a program started from here reach the Mac's shader compiler? Exit 0: yes, 1: no. Builds a text it never saw, so no cache answers; draws nothing.
// 31 December 2026: the app session that had started the queue's server ended, and every game the server started afterwards died without the compiler.
// Build: clang -fobjc-arc -framework Foundation -framework Metal tools/bench/compiler_probe.m -o runs/bin/compiler_probe
#import <Metal/Metal.h>
int main(void) {
  @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil;
    if (!d) { puts("no GPU"); return 1; }
    NSString *s = [NSString stringWithFormat:@"kernel void f(device float *a [[buffer(0)]]) { a[0] = %u; }", arc4random_uniform(1u << 30)];
    id<MTLLibrary> l = [d newLibraryWithSource:s options:nil error:&e];
    if (!l || ![d newComputePipelineStateWithFunction:[l newFunctionWithName:@"f"] error:&e]) { puts(e.localizedDescription.UTF8String); return 1; }
    puts("the shader compiler works"); return 0;
  }
}
