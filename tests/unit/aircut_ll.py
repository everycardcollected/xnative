"""aircut_ll.py: a kernel for test_aircut.m as LLVM text, without attributes as Apple's converter leaves it: two joins, and behind a question a plain part of more than 400 instructions with a choice inside."""
F = "fast"
b = []
def part(p, n, a, z):   # n steps from %a, the result %p.e
    x = a
    for i in range(n):
        b.append(f"  %{p}.m{i} = fmul {F} float {x}, {0.5 + i / 512}"); b.append(f"  %{p}.a{i} = fadd {F} float %{p}.m{i}, {z}"); b.append(f"  %{p}.x{i} = tail call {F} float @air.fma.f32(float %{p}.a{i}, float {0.25 + i / 1024}, float {a})"); x = f"%{p}.x{i}"
    return x
b += ["  %in = getelementptr inbounds float, float addrspace(1)* %0, i32 %1", "  %v = load float, float addrspace(1)* %in, align 4", "  %odd = and i32 %1, 1", "  %f = uitofp i32 %1 to float", "  %q = icmp eq i32 %odd, 0", "  br i1 %q, label %big, label %join", "big:"]
u = part("p", 80, "%v", "%f"); b += [f"  %big.q = fcmp {F} ogt float {u}, 1.0", "  %big.i = xor i32 %1, 77", "  br i1 %big.q, label %yes, label %no", "yes:"]
y = part("y", 40, u, "%v"); b += ["  br label %join", "no:"]
n = part("n", 40, u, "%f"); b += ["  br label %join", "join:", f"  %r = phi float [ %v, %2 ], [ {y}, %yes ], [ {n}, %no ]", "  %k = phi i32 [ 5, %2 ], [ %big.i, %yes ], [ 9, %no ]"]
b += ["  %kf = sitofp i32 %k to float", f"  %o = fadd {F} float %r, %kf", "  store float %o, float addrspace(1)* %in, align 4", "  ret void"]
print('''target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx26.0.0"
define void @main0(float addrspace(1)* "air-buffer-no-alias" %0, i32 %1) {''')
import re
print("\n".join(re.sub(r"(?<=[ ,])(\d+\.\d+)(?=[,)]|$)", lambda m: "0x%016X" % __import__("struct").unpack("<Q", __import__("struct").pack("<d", float(m[1])))[0], l) for l in b))
print('''}
declare float @air.fma.f32(float, float, float) #0
attributes #0 = { nounwind readnone }
!air.kernel = !{!0}
!air.version = !{!5}
!air.language_version = !{!6}
!0 = !{void (float addrspace(1)*, i32)* @main0, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"o"}
!4 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!5 = !{i32 2, i32 8, i32 0}
!6 = !{!"Metal", i32 4, i32 0, i32 0}''')
