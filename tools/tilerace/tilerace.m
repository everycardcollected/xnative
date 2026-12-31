#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <unistd.h>

enum { W=1120, H=624, Tiles=W/16*(H/16) };
enum { FF, FFNone, FG, FGNone, None, All, Chain, ChainEmpty, ChainGeom, ChainFix };
static const char *waits[]={"ff","ffnone","fg","fgnone","none","all","chain","chainempty","chaingeom","chainfix"};
// focus: pairs of passes. The first draws everywhere and is slow (this many loops a pixel) in one tile, the second draws only in that tile, so its first load follows the last store.
typedef struct { int tile, plain, wait, passes, n, corner, split, first32, mesh, focus, few, kind, slow, fixed, lanes, sync, mask, unit; double side, seconds; } Config;   // kind of the side job: 0 atomics, 1 threadgroup memory (32 KB, checked), 2 drawing on the second queue
// slow K: every pass draws everywhere and one in K of its tiles is slow (focus loops a pixel), other ones in each pass. fixed N: the same picture N times, its reference is drawn once.
// plain 1: the scene's targets with the usages that used to switch compression off; 2 (raw): allowGPUOptimizedContents=NO, as the reference always has it since v7.
// lanes: where the triangles may lie, each inside ONE 16x16 tile. 1 all tiles; 2 only even columns, 3 only odd ones; 4 the column of a pair changes with the pass; 5 only even rows; 6 the row changes with the pass;
// 7 neighbours side by side in ONE pair (columns 0 1, 4 5, 8 9 ...); 8 neighbours side by side of TWO pairs (1 2, 5 6 ...); 9 neighbours one above the other (rows 0 1, 4 5 ...): about 1,300 tiles in each of the three.
// mask: 16 bits, which tiles of each block of 4x4 tiles may be drawn (bit = row * 4 + column); -1 another pattern in every pass (whole 32x32, whole 32x16 or single tiles). unit 2: every bit stands for 32x32 pixels, 4: 64x64.
// sync 1: every pass is committed alone and the CPU waits for its end before the next one goes out (needs --split 1).
static const Config defaults={.tile=16,.wait=FF,.passes=14,.n=20000,.corner=7,.few=64,.seconds=8};
typedef struct { unsigned char depth, colour, lo, hi, clear, changed, lostClear, prior; } Cell;

#define MSL(...) @#__VA_ARGS__
static NSString *source(int corner,int useMesh) {
    NSMutableString *s=[NSMutableString stringWithString:@"#include <metal_stdlib>\n" MSL(
    using namespace metal;
    uint scramble(uint x) { x^=x>>16; x*=0x7feb352du; x^=x>>15; x*=0x846ca68bu; return x^(x>>16); }
    struct V { float4 pos [[position]]; uint2 label [[flat]]; )];
    for (int j=0;j<corner;j++) [s appendFormat:@"float4 a%d;",j];
    [s appendString:MSL(}; V makeCorner(uint v,uint4 q,uint4 f,uint lanes,uint mask) {
        uint t=v/3u, k=v%3u, seed=scramble(q.x+q.y*0x9e3779b9u);
        uint h=scramble(seed^t), g=scramble(h+13u); uint2 xy=uint2(h%1115u,g%619u);
        if ((t&3u)==0u) xy=uint2(seed%1052u,scramble(seed)%556u)+uint2(h&63u,g&63u);
        if (f.w==~0u) xy=f.yz*16u+uint2(h&7u,g&7u);
        if (lanes) {
            uint2 at=uint2(h%70u,g%39u);
            if (lanes==2u) at.x&=~1u; if (lanes==3u) at.x|=1u; if (lanes==4u) at.x=(at.x&~1u)|(q.y&1u); if (lanes==5u) at.y&=~1u; if (lanes==6u) at.y=(at.y&~1u)|(q.y&1u);
            if (lanes==7u || lanes==8u) at.x=(h%17u)*4u+((h>>9)&1u)+lanes-7u; if (lanes==9u) at.y=(g%9u)*4u+((g>>9)&1u);
            xy=at*16u+uint2((h>>20)%10u,(g>>20)%10u);
        }
        if (mask) {
            uint u=max(1u,mask>>16), left=(h>>12)%popcount(mask&65535u), bit=0;
            for (uint i=0;i<16;i++) if (mask>>i&1u) { if (!left) { bit=i; break; } left--; }
            uint2 at=(uint2(h%(69u/(4u*u)+1u),g%(38u/(4u*u)+1u))*4u+uint2(bit%4u,bit/4u))*u+uint2((h>>24)%u,(g>>24)%u);
            xy=at*16u+uint2((h>>20)%10u,(g>>20)%10u);
        }
        float2 p=float2(xy)+float2(k==1u?6: k==2u?3:0,k==2u?6:0);
        // Each pass has its own range of float bits. An odd multiplier shuffles that range without ties.
        float z=as_type<float>(q.z+((t*2654435769u)&q.w));
        V o; o.pos=float4(p/float2(560,-312)+float2(-1,1),z,1); o.label=uint2(h,q.y+1u); )];
    for (int j=0;j<corner;j++) [s appendFormat:@"o.a%d=float4((uint4(v)*%uu+uint4(1,7,31,97))*uint4(43,59,73,89)&65535u);",j,139+2*j];
    [s appendString:@"return o;}"];
    if (useMesh) [s appendString:MSL(
        [[mesh]] void triangles(mesh<V,void,192,64,topology::triangle> m, constant uint4 *q [[buffer(0)]],
                uint3 group [[threadgroup_position_in_grid]], uint i [[thread_index_in_threadgroup]]) {
            uint first=64u*group.x, count=min(64u,q[1].x-first); if (!i) m.set_primitive_count(count);
            if (i<count) for (uint j=i*3u;j<i*3u+3u;j++) { m.set_vertex(j,makeCorner(first*3u+j,q[0],q[1],q[2].y,q[2].z)); m.set_index(j,j); }
        })];
    else [s appendString:MSL(vertex V corners(uint v [[vertex_id]],constant uint4 *q [[buffer(0)]]) { return makeCorner(v,q[0],q[1],q[2].y,q[2].z); })];
    [s appendString:MSL(
    struct Out { float4 a [[color(0)]], b [[color(1)]], c [[color(2)]];
                 float4 d [[color(3)]], e [[color(4)]], f [[color(5)]]; };
    float4 tint(uint h,uint j) {
        return float4(1u+(h&31u)+35u*j,1u+((h>>8)&127u),1u+((h>>16)&127u),1u+(h>>25))/255.0f;
    }
    fragment float4 paintY(V v [[stage_in]]) { return tint(v.label.x,0); }
    fragment Out paint(V v [[stage_in]], constant uint4 *q [[buffer(0)]]) { float4 sum=0; )];
    for (int j=0;j<corner;j++) [s appendFormat:@"sum+=v.a%d;",j];
    [s appendString:MSL(
        uint2 at=uint2(v.pos.xy)/16u; bool slow=q[2].x ? scramble((at.x+at.y*70u+1u)*2654435769u+q[0].x*31u+q[0].y*7919u)%q[2].x==0u : all(at==q[1].yz);
        if (q[1].w!=~0u && q[1].w && slow) for (uint i=0;i<q[1].w;i++) sum=fract(sum*1.37f+0.11f);
        if (any(isnan(sum))) discard_fragment();
        uint h=v.label.x; Out o={tint(h,0),tint(h,1),tint(h,2),tint(h,3),tint(h,4),tint(h,5)};
        o.b.w=float(v.label.y)/255.0f; return o;
    }
    struct Cell { uchar depth, colour, lo, hi, clear, changed, lostClear, prior; };
    kernel void compareCells(uint i [[thread_position_in_grid]], device Cell *out [[buffer(0)]],
        constant uint4 &q [[buffer(1)]], array<texture2d<float,access::read>,6> a [[texture(0)]],
        depth2d<float> az [[texture(6)]], array<texture2d<float,access::read>,6> b [[texture(7)]],
        depth2d<float> bz [[texture(13)]]) {
        if (q.y && !out[i].changed) return;
        uint t=i/8u; uint2 base=16u*uint2(t%70u,t/70u)+uint2((i&1u)*8u,(i&7u)/2u*4u);
        Cell r={0,0,255,0,0,0,0,0};
        for (uint k=0;k<32;k++) {
            uint2 p=base+uint2(k%8u,k/8u);
            float z=bz.read(p); bool d=z!=az.read(p), c=false, blank=z==0;
            for (uint j=0;j<6;j++) {
                float4 x=b[j].read(p); c|=any(x!=a[j].read(p)); blank&=all(x==0.0f);
                if (j==1 && x.w>0) { uchar tag=uchar(round(x.w*255.0f)); r.lo=min(r.lo,tag); r.hi=max(r.hi,tag); }
            }
            r.depth+=d; r.colour+=c; r.clear+=blank; r.changed+=d||c; r.lostClear+=blank&&(d||c);
        }
        if (!r.hi) r.lo=0;
        if (!q.y) out[i]=r; else if (!r.changed) out[i].prior=uchar(q.y);
    }
    kernel void busy(uint i [[thread_position_in_grid]],device atomic_uint *p [[buffer(0)]]) {
        for (uint k=0;k<64;k++) atomic_fetch_add_explicit(p+((i+k)&16383u),1u,memory_order_relaxed);
    }
    kernel void crowd(uint i [[thread_index_in_threadgroup]], uint3 g [[threadgroup_position_in_grid]], device atomic_uint *bad [[buffer(0)]]) {
        threadgroup uint m[7936]; uint o=(i+37u)&127u, x=i+g.x, n=0;
        for (uint k=0;k<62;k++) m[i*62u+k]=scramble(g.x*7936u+i*62u+k);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint r=0;r<400;r++) x=x*1664525u+m[(x>>8)%7936u];
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint k=0;k<62;k++) n+=m[o*62u+k]!=scramble(g.x*7936u+o*62u+k);
        if (n || x==0x12345678u) atomic_fetch_add_explicit(bad,max(n,1u),memory_order_relaxed);
    }
    vertex float4 whole(uint v [[vertex_id]]) { return float4(v==1?3:-1,v==2?3:-1,0,1); }
    fragment float4 paintSide(float4 p [[position]]) { float4 v=p*0.001f; for (uint i=0;i<40;i++) v=fract(v*1.37f+0.11f); return v; }
    )];
    return s;
}
static id<MTLDevice> dev; static id<MTL4CommandQueue> queue; static id<MTLResidencySet> pool;
static id<MTLRenderPipelineState> draw[2]; static id<MTLDepthStencilState> depth;
static id<MTLComputePipelineState> compare, busy, crowd; static id<MTLRenderPipelineState> sideDraw;
#define requireResult(x,why) do { if (!(x)) { fprintf(stderr,"Failed %s %s\n",#x,why); exit(1); } } while(0)
#define check(x) requireResult(x,"")
#define created(x) requireResult(x,error.description.UTF8String ?: "")
static MTLPixelFormat format(int i) { return i==6?MTLPixelFormatDepth32Float:i?MTLPixelFormatRGBA8Unorm:MTLPixelFormatRGBA8Unorm_sRGB; }
static void compile(Config c) {
    NSError *error=nil; id<MTL4Compiler> compiler=[dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error]; created(compiler);
    MTLCompileOptions *opts=[MTLCompileOptions new]; opts.mathMode=MTLMathModeSafe; opts.languageVersion=MTLLanguageVersion4_0;
    MTL4LibraryDescriptor *src=[MTL4LibraryDescriptor new]; src.source=source(c.corner,c.mesh); src.options=opts;
    id<MTLLibrary> lib=[compiler newLibraryWithDescriptor:src error:&error]; created(lib);
    MTL4LibraryFunctionDescriptor *fn=[MTL4LibraryFunctionDescriptor new]; fn.library=lib;
    for (int y=0;y<=1;y++) {
        MTL4RenderPipelineDescriptor *r=c.mesh?nil:[MTL4RenderPipelineDescriptor new];
        MTL4MeshRenderPipelineDescriptor *m=c.mesh?[MTL4MeshRenderPipelineDescriptor new]:nil;
        if (m) { fn.name=@"triangles"; m.meshFunctionDescriptor=fn; m.maxTotalThreadsPerMeshThreadgroup=64; }
        else { fn.name=@"corners"; r.vertexFunctionDescriptor=fn; }
        fn.name=y?@"paintY":@"paint"; if (m) m.fragmentFunctionDescriptor=fn; else r.fragmentFunctionDescriptor=fn;
        for (int i=0;i<(y?1:6);i++) (m?m.colorAttachments:r.colorAttachments)[i].pixelFormat=format(y?1:i);
        draw[y]=[compiler newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)m ?: r compilerTaskOptions:nil error:&error]; created(draw[y]);
    }
    MTL4ComputePipelineDescriptor *p=[MTL4ComputePipelineDescriptor new]; fn.name=@"compareCells"; p.computeFunctionDescriptor=fn;
    compare=[compiler newComputePipelineStateWithDescriptor:p compilerTaskOptions:nil error:&error]; created(compare);
    fn.name=@"busy"; p.computeFunctionDescriptor=fn;
    busy=[compiler newComputePipelineStateWithDescriptor:p compilerTaskOptions:nil error:&error]; created(busy);
    fn.name=@"crowd"; p.computeFunctionDescriptor=fn;
    crowd=[compiler newComputePipelineStateWithDescriptor:p compilerTaskOptions:nil error:&error]; created(crowd); check(crowd.maxTotalThreadsPerThreadgroup>=128);
    MTL4RenderPipelineDescriptor *w=[MTL4RenderPipelineDescriptor new]; fn.name=@"whole"; w.vertexFunctionDescriptor=fn; fn.name=@"paintSide"; w.fragmentFunctionDescriptor=fn;
    w.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA8Unorm; w.colorAttachments[0].blendingState=MTL4BlendStateEnabled;
    w.colorAttachments[0].sourceRGBBlendFactor=MTLBlendFactorOne; w.colorAttachments[0].destinationRGBBlendFactor=MTLBlendFactorOne;
    sideDraw=[compiler newRenderPipelineStateWithDescriptor:w compilerTaskOptions:nil error:&error]; created(sideDraw);
}

typedef struct {
    id<MTL4CommandAllocator> mem; dispatch_semaphore_t done; double ms; unsigned seed, drawn; int tw[2], th[2];
    id<MTLBuffer> params, results; id<MTLTexture> tex[15]; id<MTL4ArgumentTable> args;
} Slot;
static void setup(Slot *s,Config c) {
    NSError *error=nil; s->mem=[dev newCommandAllocator]; check(s->mem); s->done=dispatch_semaphore_create(0);
    MTL4ArgumentTableDescriptor *a=[MTL4ArgumentTableDescriptor new]; a.maxBufferBindCount=2; a.maxTextureBindCount=14;
    a.initializeBindings=YES; s->args=[dev newArgumentTableWithDescriptor:a error:&error]; created(s->args);
    s->params=[dev newBufferWithLength:256*(2*c.passes+4) options:MTLResourceStorageModeShared]; check(s->params);
    memset(s->params.contents,0,s->params.length);
    s->results=[dev newBufferWithLength:Tiles*8*sizeof(Cell) options:MTLResourceStorageModeShared]; check(s->results);
    [pool addAllocation:s->params]; [pool addAllocation:s->results];
    for (int i=0;i<14+(c.wait>=Chain);i++) {
        MTLTextureDescriptor *d=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format(i==14?1:i%7) width:W height:H mipmapped:NO];
        d.storageMode=MTLStorageModePrivate; d.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;
        if (i<7 || c.plain) d.usage|=MTLTextureUsagePixelFormatView|MTLTextureUsageShaderWrite;
        if (i<7 || c.plain==2) d.allowGPUOptimizedContents=NO;
        s->tex[i]=[dev newTextureWithDescriptor:d]; check(s->tex[i]); [pool addAllocation:s->tex[i]];
        if (i<14) [s->args setTexture:s->tex[i].gpuResourceID atIndex:i];
    }
}
typedef id<MTL4CommandBuffer> Buffer;
static Buffer begin(Slot *s) {
    Buffer b=[dev newCommandBuffer]; check(b); [b beginCommandBufferWithAllocator:s->mem]; [b useResidencySet:pool]; return b;
}
static void commit(Slot *s,id<MTL4CommandQueue> q,Buffer __strong *buffers,int count) {
    MTL4CommitOptions *opts=[MTL4CommitOptions new];
    [opts addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
        if (f.error) { fprintf(stderr,"GPU error %s\n",f.error.description.UTF8String); _exit(1); }
        s->ms=(f.GPUEndTime-f.GPUStartTime)*1000; dispatch_semaphore_signal(s->done);
    }];
    [q commit:buffers count:count options:opts];
}
static void barrier(id<MTL4CommandEncoder> e,int w,int mesh) {
    MTLStages geometry=MTLStageVertex|(mesh?MTLStageObject|MTLStageMesh:0);
    if (w!=None) [e barrierAfterQueueStages:w==All?MTLStageAll:MTLStageFragment
        beforeStages:w==All?MTLStageAll:w==FG||w==FGNone?geometry:MTLStageFragment
        visibilityOptions:w==FGNone||w==FFNone?MTL4VisibilityOptionNone:MTL4VisibilityOptionDevice];
}
static unsigned span(Config c) { return 1u<<(32-__builtin_clz((c.n-1)|1)); }
enum { Reference, Scene, Y };
static unsigned scramble(unsigned x) { x^=x>>16; x*=0x7feb352du; x^=x>>15; x*=0x846ca68bu; return x^(x>>16); }
static void slowTile(unsigned seed,int p,unsigned *xy) {
    unsigned h=scramble(seed+(unsigned)p*0x9e3779b9u); xy[0]=(h%1052u+32u)/16u; xy[1]=(scramble(h)%556u+32u)/16u;
}
static unsigned pattern(Config c,unsigned seed,int p) {
    if (c.mask>0) return (unsigned)c.mask;
    unsigned h=scramble(seed*7919u+(unsigned)p*104729u+5u), m=0;
    if (h%3==0) { for (int i=0;i<4;i++) if (h>>(8+i)&1) m|=0x33u<<(i%2*2+i/2*8); }        // whole blocks of 32x32
    else if (h%3==1) { for (int i=0;i<8;i++) if (h>>(8+i)&1) m|=3u<<(i%2*2+i/2*4); }     // whole pairs, 32x16
    else { m=h>>8&65535u; if (h>>24&1) m&=scramble(h)&65535u; if (h>>25&1) m&=scramble(h+1)&65535u; }
    return m ? m : 1u;
}
static void render(Slot *s,Config c,Buffer b,int p,int target,int w) {
    int y=target==Y, second=c.focus && !c.slow && !y && (p&1), n=y?200:second?c.few:c.n, slot=p+y*c.passes; MTL4RenderPassDescriptor *r=[MTL4RenderPassDescriptor new];
    if (target==Scene && (!c.first32 || p>=2)) { r.tileWidth=c.tile==3216?32:c.tile; r.tileHeight=c.tile==3216?16:c.tile; }
    if (!y) r.depthAttachment.clearDepth=0;
    for (int i=0;i<(y?1:7);i++) {
        MTLRenderPassAttachmentDescriptor *a=i==6?(id)r.depthAttachment:r.colorAttachments[i];
        if (i<6) r.colorAttachments[i].clearColor=MTLClearColorMake(0,0,0,0);
        a.texture=s->tex[target*7+i]; a.loadAction=p?MTLLoadActionLoad:MTLLoadActionClear; a.storeAction=MTLStoreActionStore;
    }
    id<MTL4RenderCommandEncoder> e=[b renderCommandEncoderWithDescriptor:r]; check(e); barrier(e,w,c.mesh);
    if (!y) { s->tw[target]=(int)e.tileWidth; s->th[target]=(int)e.tileHeight; }
    if (!y || c.wait!=ChainEmpty) {
        unsigned *q=(unsigned *)s->params.contents+64*slot;
        q[0]=s->seed; q[1]=p; q[2]=0x3f800000u-span(c)*(c.passes-p); q[3]=span(c)-1; q[4]=n; q[5]=q[6]=q[7]=0; q[8]=(unsigned)c.slow; q[9]=(unsigned)c.lanes; q[10]=c.mask ? pattern(c,s->seed,p)|(unsigned)MAX(1,c.unit)<<16 : 0;
        if (c.focus && !y) { slowTile(s->seed,p&~1,q+5); q[7]=second?~0u:(unsigned)c.focus; }
        [s->args setAddress:s->params.gpuAddress+256*slot atIndex:0];
        [e setViewport:(MTLViewport){0,0,W,H,0,1}]; [e setArgumentTable:s->args atStages:(c.mesh?MTLRenderStageMesh:MTLRenderStageVertex)|MTLRenderStageFragment];
        [e setRenderPipelineState:draw[y]]; if (!y) [e setDepthStencilState:depth];
        if (c.mesh) [e drawMeshThreadgroups:(MTLSize){(n+63)/64,1,1} threadsPerObjectThreadgroup:(MTLSize){1,1,1} threadsPerMeshThreadgroup:(MTLSize){64,1,1}];
        else [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3*n];
    }
    [e endEncoding];
}
enum { Picture, Plant, History };
static void submit(Slot *s,Config c,int mode) {
    [s->mem reset]; Buffer list[255]; int count=0, replay=mode==History, total=replay?c.passes-1:2*c.passes;
    const int from=!replay && c.fixed && s->drawn==s->seed ? c.passes : 0;   // its reference is still there
    s->drawn=replay ? 0 : s->seed;
    for (int j=from;j<total;j++) {
        int p=j%c.passes, test=j>=c.passes, w=test&&p?c.wait:All;
        // Keep the reference fixed. Start each new group of K test passes in a fresh buffer.
        if (j==from || (test && p && c.split && !(p%c.split))) {
            if (count) { [list[count-1] endCommandBuffer]; if (c.sync) { commit(s,queue,list,count); dispatch_semaphore_wait(s->done,DISPATCH_TIME_FOREVER); count=0; } }
            list[count++]=begin(s);
        }
        Buffer b=list[count-1];
        // Test whether a wait in Y also orders the scene encoder that follows it.
        if (w>=Chain) { render(s,c,b,p,Y,w==ChainGeom?FG:FF); w=w==ChainFix?FF:None; }
        render(s,c,b,p,test?Scene:Reference,w);
        if (!replay && j+1<total) continue;
        if (mode==Plant) { // Clear the bottom three cells on the right of one tile.
            id<MTL4ComputeCommandEncoder> z=[b computeCommandEncoder]; check(z); barrier(z,All,0);
            for (int i=7;i<14;i++) [z copyFromBuffer:s->params sourceOffset:512*c.passes sourceBytesPerRow:32
                sourceBytesPerImage:384 sourceSize:MTLSizeMake(8,12,1) toTexture:s->tex[i] destinationSlice:0
                destinationLevel:0 destinationOrigin:MTLOriginMake(328,164,0)];
            [z endEncoding];
        }
        id<MTL4ComputeCommandEncoder> k=[b computeCommandEncoder]; check(k); barrier(k,All,0);
        // Pass zero supplies a zero tag for the final comparison. In a replay the next pass supplies p+1.
        [s->args setAddress:s->results.gpuAddress atIndex:0]; [s->args setAddress:s->params.gpuAddress+256*(replay?p+1:0) atIndex:1];
        [k setArgumentTable:s->args]; [k setComputePipelineState:compare];
        [k dispatchThreads:MTLSizeMake(Tiles*8,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [k endEncoding];
    }
    [list[count-1] endCommandBuffer]; commit(s,queue,list,count);
}
static void finish(Slot *s) { dispatch_semaphore_wait(s->done,DISPATCH_TIME_FOREVER); }
static atomic_bool running;
static double sideJob(double target,id<MTLBuffer> data,int kind,id<MTLTexture> canvas) {
    id<MTL4CommandQueue> q=[dev newMTL4CommandQueue]; check(q);
    Slot jobs[2]={0}; int sent=0,done=0; double total=0;
    MTL4ArgumentTableDescriptor *d=[MTL4ArgumentTableDescriptor new]; d.maxBufferBindCount=1;
    NSError *error=nil; id<MTL4ArgumentTable> args=[dev newArgumentTableWithDescriptor:d error:&error]; created(args);
    [args setAddress:data.gpuAddress atIndex:0]; double groups[2]={kind==2?1:128,kind==2?1:128};
    for (int i=0;i<2;i++) { jobs[i].mem=[dev newCommandAllocator]; check(jobs[i].mem); jobs[i].done=dispatch_semaphore_create(0); }
    // Keep a second job queued and scale each job from its own last feedback time.
    for (;;) @autoreleasepool {
        if (sent-done==2 || !running) {
            if (sent==done) return done?total/done:0;
            int i=done++%2; finish(jobs+i); total+=jobs[i].ms;
            groups[i]=fmin(kind==2?4000:131072,fmax(1,groups[i]*fmin(4,target/fmax(0.001,jobs[i].ms))));
        } else {
            int i=sent++%2; Slot *s=jobs+i; [s->mem reset]; Buffer b=begin(s);
            if (kind==2) {
                MTL4RenderPassDescriptor *r=[MTL4RenderPassDescriptor new]; r.colorAttachments[0].texture=canvas; r.colorAttachments[0].loadAction=MTLLoadActionLoad; r.colorAttachments[0].storeAction=MTLStoreActionStore;
                id<MTL4RenderCommandEncoder> e=[b renderCommandEncoderWithDescriptor:r]; check(e); barrier(e,All,0); [e setRenderPipelineState:sideDraw];
                for (int k=0;k<(int)groups[i];k++) [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e endEncoding]; [b endCommandBuffer]; commit(s,q,&b,1); continue;
            }
            id<MTL4ComputeCommandEncoder> e=[b computeCommandEncoder]; check(e); barrier(e,All,0);
            [e setComputePipelineState:kind?crowd:busy]; [e setArgumentTable:args];
            [e dispatchThreadgroups:MTLSizeMake(groups[i],1,1) threadsPerThreadgroup:MTLSizeMake(128,1,1)];
            [e endEncoding]; [b endCommandBuffer]; commit(s,q,&b,1);
        }
    }
}
typedef struct { long count,colour,depth,both,changed,clear,prior,cells; int tile; unsigned seed; Cell sample[8]; } Shape;
static int lostEven[2][2], lostAt[24][3], nLost, first4[9];   // by odd column and odd row; the first ones: seed, column, row; how many of the first cells (in 8x8 order) are whole
// TILERACE_DUMP: a file for the raw bytes of the first lost tiles and their left and right neighbours, 48x16 pixels: 16 numbers (seed, column, row, tile code, wait, passes, triangles, focus, slow, few, plain, first column, 0...), then
// six colours and depth of the reference and of the scene, 4 bytes a pixel.
static void dumpTile(Slot *s,Config c,int t) {
    static int left=40; static id<MTLBuffer> out; const char *path=getenv("TILERACE_DUMP"); if (!path || left<=0) return;
    left--; if (!out) { out=[dev newBufferWithLength:14*3072 options:MTLResourceStorageModeShared]; check(out); }
    [pool addAllocation:out]; [pool commit];
    int x=t%70, first=x?x>68?67:x-1:0; [s->mem reset]; Buffer b=begin(s); id<MTL4ComputeCommandEncoder> e=[b computeCommandEncoder]; check(e); barrier(e,All,0);
    for (int i=0;i<14;i++) [e copyFromTexture:s->tex[i] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(first*16,t/70*16,0) sourceSize:MTLSizeMake(48,16,1)
        toBuffer:out destinationOffset:3072*i destinationBytesPerRow:192 destinationBytesPerImage:0];
    [e endEncoding]; [b endCommandBuffer]; commit(s,queue,&b,1); dispatch_semaphore_wait(s->done,DISPATCH_TIME_FOREVER);
    int head[16]={(int)s->seed,x,t/70,c.tile,c.wait,c.passes,c.n,c.focus,c.slow,c.few,c.plain,first,c.lanes,c.mask,c.split,c.sync}; FILE *f=fopen(path,"ab"); check(f);
    fwrite(head,sizeof head,1,f); fwrite(out.contents,14*3072,1,f); fclose(f);
}
static int collect(Slot *s,Config c,Shape *bins,int *pairs,int control) {
    int damaged=0, low=c.passes; Cell *v=s->results.contents;
    for (int t=0;t<Tiles;t++,v+=8) {
        int mask=0,d=0,col=0;
        for (int i=0;i<8;i++) { if (v[i].changed) mask|=1<<i; d+=v[i].depth; col+=v[i].colour; }
        if (control) check(mask==(control==2 && t==720?0xa8:0));
        if (!mask) continue;
        // On damaged pictures, replay the reference to find exact matches after earlier passes.
        if (!control) dumpTile(s,c,t);
        if (!damaged && !control && c.passes>1 && !getenv("TILERACE_DUMP")) { submit(s,c,History); finish(s); }   // the replay would write over the reference
        Shape *h=bins+mask; damaged++;
        if (!control) {
            static const int order[8]={0,2,1,3,4,6,5,7}; int k=0; while (k<8 && !(mask>>order[k]&1)) k++;
            first4[k]++; lostEven[t%70&1][t/70&1]++; if (nLost<24) { lostAt[nLost][0]=(int)s->seed; lostAt[nLost][1]=t%70; lostAt[nLost][2]=t/70; } nLost++;
        } h->colour+=!d; h->depth+=!col; h->both+=d&&col;
        if (!h->count++) { h->tile=t; h->seed=s->seed; memcpy(h->sample,v,sizeof(h->sample)); }
        for (int i=0;i<8;i++) if (v[i].changed) {
            if (control) check(v[i].clear==32 && v[i].lo==0 && v[i].hi==0 && v[i].depth==32 && v[i].colour==32);
            if (v[i].lo && v[i].lo<low) low=v[i].lo;
            h->changed+=v[i].changed; h->clear+=v[i].lostClear; h->prior+=!!v[i].prior; h->cells++;
        }
    }
    // Count each picture once. The lowest surviving tag suggests a boundary, but cannot prove it.
    if (damaged && !control) pairs[low<c.passes?low:0]++;
    return damaged;
}
static void report(Shape *bins) {
    for (int n=0;n<12;n++) {
        int m=0; for (int i=1;i<256;i++) if (bins[i].count>bins[m].count) m=i;
        if (!m) break;
        Shape h=bins[m]; bins[m].count=0;
        for (int i=0;i<8;i++) { if (!(i%2)) putchar(i?'/':' '); putchar(m&(1<<i)?'#':'.'); }
        printf("=%ld colour=%ld depth=%ld both=%ld clear=%.2f%% prior=%ld/%ld sample=%u@%d,%d",h.count,h.colour,
            h.depth,h.both,100.0*h.clear/h.changed,h.prior,h.cells,h.seed,16*(h.tile%70),16*(h.tile/70));
        for (int i=0;i<8;i++) if (m&(1<<i)) {
            Cell r=h.sample[i]; printf(" [%d d%d c%d pass%d..%d zero%d prior%d]",i,r.depth,r.colour,r.lo-1,r.hi-1,r.clear,r.prior-1);
        }
    }
    puts("");
}
static double now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC)*1e-9; }
static void timeout(int sig) {
    (void)sig; const char msg[]="Stopped early at the 100 second limit\n";
    write(STDERR_FILENO,msg,sizeof(msg)-1); _exit(124);
}
static double deadline;
static BOOL run(Config c,BOOL control) {
    static int last=-1; int key=2*c.corner+c.mesh; if (last!=key) { compile(c); last=key; }
    NSError *error=nil; pool=[dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error]; created(pool);
    Shape bins[256]={0}; Slot slots[3]={0}; int pairs[256]={0};
    for (int i=0;i<(control?1:3);i++) setup(slots+i,c);
    dispatch_group_t group=dispatch_group_create(); __block double sideMs=0;
    id<MTLBuffer> data=nil;
    if (c.side) {
        data=[dev newBufferWithLength:65536 options:MTLResourceStorageModeShared]; check(data); memset(data.contents,0,data.length);
        MTLTextureDescriptor *t=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1920 height:1080 mipmapped:NO];
        t.storageMode=MTLStorageModePrivate; t.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead; id<MTLTexture> canvas=[dev newTextureWithDescriptor:t]; check(canvas);
        [pool addAllocation:data]; [pool addAllocation:canvas]; [pool commit]; running=true; id<MTLBuffer> d=data;
        dispatch_group_async(group,dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{ sideMs=sideJob(c.side,d,c.kind,canvas); });
    } else [pool commit];
    for (int i=1;control && i<=2;i++) {
        fprintf(stderr,"Checking %s\n",i==1?"two references":"one partly cleared tile");
        submit(slots,c,i==1?Picture:Plant); finish(slots); collect(slots,c,bins,pairs,i);
    }
    if (control) { fprintf(stderr,"Controls passed\n"); return YES; }
    double end=now()+c.seconds, ms=0, estimate=0; int sent=0,done=0,bad=0,tiles=0,flight=1;
    // Time the first picture alone. Reuse each slot only after its own feedback arrives.
    for (;;) @autoreleasepool {
        int pending=sent-done;
        if (pending<flight && now()+estimate*(pending+1)<fmin(end,deadline)) {
            Slot *s=slots+sent%flight; sent++; s->seed=c.fixed ? 1+(sent-1)/c.fixed : sent; submit(s,c,Picture);
        } else if (pending) {
            Slot *s=slots+done%flight; finish(s); ms+=s->ms;
            if (!done) { estimate=s->ms/1000; if (s->ms<=100) flight=3; }
            int n=collect(s,c,bins,pairs,0); bad+=n>0; tiles+=n; done++;
        } else break;
    }
    running=false; dispatch_group_wait(group,DISPATCH_TIME_FOREVER);
    printf("tiles=%s actual=%dx%d ref=%dx%d targets=%s wait=%s passes=%d triangles=%d corner=%d split=%d side=%g seconds=%g "
           "first32=%d mesh=%d focus=%d few=%d sidekind=%d slow=%d fixed=%d lanes=%d sync=%d mask=%x/%d sidebad=%u side_ms=%.3f flight=%d pictures=%d gpu_ms=%.3f damaged=%d tiles_lost=%d",c.tile==16?"16":c.tile==3216?"32x16":c.tile?"32":"own",
           slots->tw[1],slots->th[1],slots->tw[0],slots->th[0],c.plain==2?"raw":c.plain?"plain":"packed",waits[c.wait],c.passes,c.n,
           c.corner,c.split,c.side,c.seconds,c.first32,c.mesh,c.focus,c.few,c.kind,c.slow,c.fixed,c.lanes,c.sync,(unsigned)c.mask&0xfffffu,c.unit,c.side && c.kind==1 ? *(unsigned *)data.contents : 0,sideMs,flight,done,done?ms/done:0,bad,tiles);
    if (bad) {
        printf(" | column even %d odd %d, row even %d odd %d | whole cells first 0:%d 1:%d 2:%d 3:%d 4:%d 5:%d 6:%d 7:%d | at",lostEven[0][0]+lostEven[0][1],lostEven[1][0]+lostEven[1][1],lostEven[0][0]+lostEven[1][0],lostEven[0][1]+lostEven[1][1],
               first4[0],first4[1],first4[2],first4[3],first4[4],first4[5],first4[6],first4[7]);
        for (int i=0;i<nLost && i<24;i++) printf(" %d:%d,%d",lostAt[i][0],lostAt[i][1],lostAt[i][2]);
        printf(" | pairs unknown=%d",pairs[0]);
    }
    memset(lostEven,0,sizeof lostEven); memset(first4,0,sizeof first4); nLost=0;
    for (int p=1;p<c.passes;p++) if (pairs[p]) printf(" %d->%d=%d",p-1,p,pairs[p]);
    report(bins); return end<=deadline && now()<deadline;
}
static void usage(void) {
    fprintf(stderr,"tilerace [--tiles own|32|16|32x16 --first32 --mesh --targets packed|plain --wait ff|ffnone|fg|fgnone|none|all|chain|chainempty|chaingeom|chainfix "
        "--passes 1..255 --triangles 1..20000000 --corner 0..7 --focus LOOPS --few N --slow K --fixed N --lanes 0..9 --sync 0|1 --mask HEX|rand --unit 1|2|4 --split K --side ms --sidekind 0|1|2 --seconds S] [ / ... ]\n"); exit(2);
}
static Config parse(int argc,char **argv,int *index) {
    Config c=defaults;
    while (*index<argc) {
        char *key=argv[(*index)++];
        if (!strcmp(key,"/")) { if (*index==argc) usage(); break; }
        if (!strcmp(key,"--first32")) { c.first32=1; continue; }
        if (!strcmp(key,"--mesh")) { c.mesh=1; continue; }
        char *v=argv[(*index)++], *tail; if (!v) usage();
        if (!strcmp(key,"--wait")) {
            for (c.wait=0;c.wait<=ChainFix && strcmp(v,waits[c.wait]);c.wait++) {}
            if (c.wait>ChainFix) usage();
        } else if (!strcmp(key,"--mask")) { c.mask=!strcmp(v,"rand")?-1:(int)(strtoul(v,NULL,16)&65535u); if (!c.mask) usage();
        } else if (!strcmp(key,"--targets")) { c.plain=!strcmp(v,"plain")?1:!strcmp(v,"raw")?2:0; if (!c.plain && strcmp(v,"packed")) usage(); }
        else if (!strcmp(key,"--tiles")) { c.tile=!strcmp(v,"own")?0:!strcmp(v,"32")?32:!strcmp(v,"16")?16:!strcmp(v,"32x16")?3216:-1; if (c.tile<0) usage(); }
        else {
            double x=strtod(v,&tail); if (!*v || *tail || !isfinite(x) || x<0) usage();
            if (!strcmp(key,"--seconds") && x>0) c.seconds=x;
            else if (!strcmp(key,"--side")) c.side=x;
            else if (x!=floor(x) || x>INT_MAX) usage();
            else if (!strcmp(key,"--split")) c.split=x;
            else if (!strcmp(key,"--focus")) c.focus=x;
            else if (!strcmp(key,"--few") && x>=1) c.few=x;
            else if (!strcmp(key,"--sidekind") && x<=2) c.kind=x;
            else if (!strcmp(key,"--slow")) c.slow=x;
            else if (!strcmp(key,"--fixed")) c.fixed=x;
            else if (!strcmp(key,"--lanes") && x<=9) c.lanes=x;
            else if (!strcmp(key,"--sync") && x<=1) c.sync=x;
            else if (!strcmp(key,"--unit") && x>=1 && x<=4) c.unit=x;
            else if (!strcmp(key,"--passes") && x>=1 && x<=255) c.passes=x;
            else if (!strcmp(key,"--triangles") && x>=1 && x<=20000000) c.n=x;
            else if (!strcmp(key,"--corner") && x<=7) c.corner=x;
            else usage();
        }
    }
    if ((uint64_t)span(c)*c.passes>0x3f000000) { fprintf(stderr,"Use fewer passes for distinct depths\n"); usage(); }
    return c;
}
int main(int argc,char **argv) { @autoreleasepool {
    signal(SIGALRM,timeout); alarm(100); deadline=now()+98; setlinebuf(stdout);
    int index=1,count=0; Config settings[argc]; do { settings[count++]=parse(argc,argv,&index); } while (index<argc);
    dev=MTLCreateSystemDefaultDevice(); check(dev); queue=[dev newMTL4CommandQueue]; check(queue);
    MTLDepthStencilDescriptor *d=[MTLDepthStencilDescriptor new]; d.depthWriteEnabled=YES; d.depthCompareFunction=MTLCompareFunctionGreater;
    depth=[dev newDepthStencilStateWithDescriptor:d]; check(depth);
    Config safe=defaults; safe.tile=0; safe.plain=1; safe.wait=All; run(safe,YES);
    for (int i=0;i<count;i++) @autoreleasepool {
        if (now()>=deadline || !run(settings[i],NO)) { fprintf(stderr,"Stopped early for the 100 second limit\n"); return 124; }
    }
    return 0;
} }
