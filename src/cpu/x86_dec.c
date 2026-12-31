/* Table-driven x86-64 decoder. Each row: map, mandatory prefix, opcode, /ext, flags, op, operand template. */
#include "x86_dec.h"
#include <pthread.h>
#include <string.h>

enum { F_VEX = 1, F_LEG = 2, F_W0 = 4, F_W1 = 8, F_L0 = 16, F_L1 = 32, F_LOCK = 64, F_D64 = 128, F_PLUSR = 256,
       F_MEM = 512, F_REG = 1024, F_CC = 2048, F_F64 = 4096, F_REPOK = 8192 };
enum { PP_NONE = 0, PP_66 = 1, PP_F3 = 2, PP_F2 = 3, PP_ANY = 4 };
#define NOEXT 0xff

typedef struct { uint8_t map, pp, opc, ext; uint16_t flags; uint16_t op; const char *t; } row;

/* operand template: two letters each.
 * E? modrm.rm GPR/mem, G? modrm.reg GPR, M? mem only, R? reg-only GPR, Z? opcode-low3 GPR, A? accumulator, B? VEX.vvvv GPR
 *   sizes: b w d q v(opsize) y(4/8 by W) z(0: no size)
 * I: b(zext8) s(sext8) z(imm16/32 sext) v(full) w(imm16);  J: b z;  C1: CL; N1: const 1; D0: DX?
 * V modrm.reg vec, H vvvv (legacy: = V), W rm vec/mem, U rm vec reg-only, L is4, X0 implicit xmm0
 *   sizes: x(16/32 by L) o(16) y(32) d(4) q(8) w(2) b(1) h(half of x) f(quarter) e(eighth) for memory; register view uses xmm unless x/y */
#define ALU(base, OP) \
    {0,4,base+0,NOEXT,F_LEG|F_LOCK,X_##OP,"EbGb"},{0,4,base+1,NOEXT,F_LEG|F_LOCK,X_##OP,"EvGv"}, \
    {0,4,base+2,NOEXT,F_LEG,X_##OP,"GbEb"},{0,4,base+3,NOEXT,F_LEG,X_##OP,"GvEv"}, \
    {0,4,base+4,NOEXT,F_LEG,X_##OP,"AbIb"},{0,4,base+5,NOEXT,F_LEG,X_##OP,"AvIz"}
#define GRP1(n, OP) {0,4,0x80,n,F_LEG|F_LOCK,X_##OP,"EbIb"},{0,4,0x81,n,F_LEG|F_LOCK,X_##OP,"EvIz"},{0,4,0x83,n,F_LEG|F_LOCK,X_##OP,"EvIs"}
#define GRP2(n, OP) {0,4,0xC0,n,F_LEG,X_##OP,"EbIb"},{0,4,0xC1,n,F_LEG,X_##OP,"EvIb"},{0,4,0xD0,n,F_LEG,X_##OP,"EbN1"}, \
    {0,4,0xD1,n,F_LEG,X_##OP,"EvN1"},{0,4,0xD2,n,F_LEG,X_##OP,"EbC1"},{0,4,0xD3,n,F_LEG,X_##OP,"EvC1"}
#define FP4(opc, N) {1,0,opc,NOEXT,0,X_##N##PS,"VxHxWx"},{1,1,opc,NOEXT,0,X_##N##PD,"VxHxWx"},{1,2,opc,NOEXT,0,X_##N##SS,"VoHoWd"},{1,3,opc,NOEXT,0,X_##N##SD,"VoHoWq"}
#define I3(opc, N) {1,1,opc,NOEXT,0,X_##N,"VxHxWx"}
#define I38(opc, N) {2,1,opc,NOEXT,0,X_##N,"VxHxWx"}

static const row rows[] = {
    ALU(0x00,ADD), ALU(0x08,OR), ALU(0x10,ADC), ALU(0x18,SBB), ALU(0x20,AND), ALU(0x28,SUB), ALU(0x30,XOR),
    {0,4,0x38,NOEXT,F_LEG,X_CMP,"EbGb"},{0,4,0x39,NOEXT,F_LEG,X_CMP,"EvGv"},{0,4,0x3A,NOEXT,F_LEG,X_CMP,"GbEb"},
    {0,4,0x3B,NOEXT,F_LEG,X_CMP,"GvEv"},{0,4,0x3C,NOEXT,F_LEG,X_CMP,"AbIb"},{0,4,0x3D,NOEXT,F_LEG,X_CMP,"AvIz"},
    GRP1(0,ADD), GRP1(1,OR), GRP1(2,ADC), GRP1(3,SBB), GRP1(4,AND), GRP1(5,SUB), GRP1(6,XOR),
    {0,4,0x80,7,F_LEG,X_CMP,"EbIb"},{0,4,0x81,7,F_LEG,X_CMP,"EvIz"},{0,4,0x83,7,F_LEG,X_CMP,"EvIs"},
    GRP2(0,ROL), GRP2(1,ROR), GRP2(4,SHL), GRP2(5,SHR), GRP2(6,SHL), GRP2(7,SAR),
    {0,4,0x50,NOEXT,F_LEG|F_D64|F_PLUSR,X_PUSH,"Zv"},{0,4,0x58,NOEXT,F_LEG|F_D64|F_PLUSR,X_POP,"Zv"},
    {0,4,0x63,NOEXT,F_LEG,X_MOVSXD,"GvEd"},
    {0,4,0x68,NOEXT,F_LEG|F_D64,X_PUSH,"Iz"},{0,4,0x6A,NOEXT,F_LEG|F_D64,X_PUSH,"Is"},
    {0,4,0x69,NOEXT,F_LEG,X_IMUL2,"GvEvIz"},{0,4,0x6B,NOEXT,F_LEG,X_IMUL2,"GvEvIs"},
    {0,4,0x70,NOEXT,F_LEG|F_CC|F_F64,X_JCC,"Jb"},
    {0,4,0x84,NOEXT,F_LEG,X_TEST,"EbGb"},{0,4,0x85,NOEXT,F_LEG,X_TEST,"EvGv"},
    {0,4,0x86,NOEXT,F_LEG|F_LOCK,X_XCHG,"EbGb"},{0,4,0x87,NOEXT,F_LEG|F_LOCK,X_XCHG,"EvGv"},
    {0,4,0x88,NOEXT,F_LEG,X_MOV,"EbGb"},{0,4,0x89,NOEXT,F_LEG,X_MOV,"EvGv"},{0,4,0x8A,NOEXT,F_LEG,X_MOV,"GbEb"},{0,4,0x8B,NOEXT,F_LEG,X_MOV,"GvEv"},
    {0,4,0x8D,NOEXT,F_LEG|F_MEM,X_LEA,"GvMz"},{0,4,0x8F,0,F_LEG|F_D64,X_POP,"Ev"},
    {0,4,0x90,NOEXT,F_LEG|F_PLUSR,X_XCHG,"ZvAv"},
    {0,4,0x98,NOEXT,F_LEG,X_CBW,""},{0,4,0x99,NOEXT,F_LEG,X_CWD,""},
    {0,4,0x9C,NOEXT,F_LEG|F_F64,X_PUSHF,""},{0,4,0x9D,NOEXT,F_LEG|F_F64,X_POPF,""},
    {0,4,0xA4,NOEXT,F_LEG|F_REPOK,X_MOVS,"b1"},{0,4,0xA5,NOEXT,F_LEG|F_REPOK,X_MOVS,"v1"},
    {0,4,0xAA,NOEXT,F_LEG|F_REPOK,X_STOS,"b1"},{0,4,0xAB,NOEXT,F_LEG|F_REPOK,X_STOS,"v1"},
    {0,4,0xA8,NOEXT,F_LEG,X_TEST,"AbIb"},{0,4,0xA9,NOEXT,F_LEG,X_TEST,"AvIz"},
    {0,4,0xB0,NOEXT,F_LEG|F_PLUSR,X_MOV,"ZbIb"},{0,4,0xB8,NOEXT,F_LEG|F_PLUSR,X_MOV,"ZvIv"},
    {0,4,0xC2,NOEXT,F_LEG|F_F64,X_RET,"Iw"},{0,4,0xC3,NOEXT,F_LEG|F_F64,X_RET,""},
    {0,4,0xC6,0,F_LEG,X_MOV,"EbIb"},{0,4,0xC7,0,F_LEG,X_MOV,"EvIz"},
    {0,4,0xC9,NOEXT,F_LEG|F_F64,X_LEAVE,""},{0,4,0xCC,NOEXT,F_LEG,X_INT3,""},{0,4,0xCD,NOEXT,F_LEG,X_INT,"Ib"},
    {0,4,0xE3,NOEXT,F_LEG|F_F64,X_JRCXZ,"Jb"},
    {0,4,0xE8,NOEXT,F_LEG|F_F64,X_CALL,"Jz"},{0,4,0xE9,NOEXT,F_LEG|F_F64,X_JMP,"Jz"},{0,4,0xEB,NOEXT,F_LEG|F_F64,X_JMP,"Jb"},
    {0,4,0xF5,NOEXT,F_LEG,X_CMC,""},{0,4,0xF8,NOEXT,F_LEG,X_CLC,""},{0,4,0xF9,NOEXT,F_LEG,X_STC,""},{0,4,0xFC,NOEXT,F_LEG,X_CLD,""},
    {0,4,0xF6,0,F_LEG,X_TEST,"EbIb"},{0,4,0xF6,1,F_LEG,X_TEST,"EbIb"},{0,4,0xF6,2,F_LEG|F_LOCK,X_NOT,"Eb"},{0,4,0xF6,3,F_LEG|F_LOCK,X_NEG,"Eb"},
    {0,4,0xF6,4,F_LEG,X_MUL,"Eb"},{0,4,0xF6,5,F_LEG,X_IMUL,"Eb"},{0,4,0xF6,6,F_LEG,X_DIV,"Eb"},{0,4,0xF6,7,F_LEG,X_IDIV,"Eb"},
    {0,4,0xF7,0,F_LEG,X_TEST,"EvIz"},{0,4,0xF7,1,F_LEG,X_TEST,"EvIz"},{0,4,0xF7,2,F_LEG|F_LOCK,X_NOT,"Ev"},{0,4,0xF7,3,F_LEG|F_LOCK,X_NEG,"Ev"},
    {0,4,0xF7,4,F_LEG,X_MUL,"Ev"},{0,4,0xF7,5,F_LEG,X_IMUL,"Ev"},{0,4,0xF7,6,F_LEG,X_DIV,"Ev"},{0,4,0xF7,7,F_LEG,X_IDIV,"Ev"},
    {0,4,0xFE,0,F_LEG|F_LOCK,X_INC,"Eb"},{0,4,0xFE,1,F_LEG|F_LOCK,X_DEC,"Eb"},
    {0,4,0xFF,0,F_LEG|F_LOCK,X_INC,"Ev"},{0,4,0xFF,1,F_LEG|F_LOCK,X_DEC,"Ev"},
    {0,4,0xFF,2,F_LEG|F_F64,X_CALLI,"Ev"},{0,4,0xFF,4,F_LEG|F_F64,X_JMPI,"Ev"},{0,4,0xFF,6,F_LEG|F_D64,X_PUSH,"Ev"},

    /* 0F integer */
    {1,4,0x0B,NOEXT,F_LEG,X_UD2,""},{1,4,0x0D,NOEXT,F_LEG|F_MEM,X_PREFETCH,"Mb"},
    {1,4,0x18,NOEXT,F_LEG|F_MEM,X_PREFETCH,"Mb"},{1,4,0x1F,NOEXT,F_LEG,X_NOP,"Ev"},{1,4,0x1E,NOEXT,F_LEG,X_NOP,"Ev"},
    {1,4,0x31,NOEXT,F_LEG,X_RDTSC,""},{1,4,0x40,NOEXT,F_LEG|F_CC,X_CMOV,"GvEv"},
    {1,4,0x80,NOEXT,F_LEG|F_CC|F_F64,X_JCC,"Jz"},{1,4,0x90,NOEXT,F_LEG|F_CC,X_SETCC,"Eb"},
    {1,4,0xA2,NOEXT,F_LEG,X_CPUID,""},{1,4,0xA3,NOEXT,F_LEG,X_BT,"EvGv"},{1,4,0xAB,NOEXT,F_LEG|F_LOCK,X_BTS,"EvGv"},
    {1,4,0xB3,NOEXT,F_LEG|F_LOCK,X_BTR,"EvGv"},{1,4,0xBB,NOEXT,F_LEG|F_LOCK,X_BTC,"EvGv"},
    {1,4,0xBA,4,F_LEG,X_BT,"EvIb"},{1,4,0xBA,5,F_LEG|F_LOCK,X_BTS,"EvIb"},{1,4,0xBA,6,F_LEG|F_LOCK,X_BTR,"EvIb"},{1,4,0xBA,7,F_LEG|F_LOCK,X_BTC,"EvIb"},
    {1,4,0xA4,NOEXT,F_LEG,X_SHLD,"EvGvIb"},{1,4,0xA5,NOEXT,F_LEG,X_SHLD,"EvGvC1"},{1,4,0xAC,NOEXT,F_LEG,X_SHRD,"EvGvIb"},{1,4,0xAD,NOEXT,F_LEG,X_SHRD,"EvGvC1"},
    {1,0,0xAE,2,F_MEM,X_LDMXCSR,"Md"},{1,0,0xAE,3,F_MEM,X_STMXCSR,"Md"},
    {1,0,0xAE,5,F_LEG|F_REG,X_LFENCE,""},{1,0,0xAE,6,F_LEG|F_REG,X_MFENCE,""},{1,0,0xAE,7,F_LEG|F_REG,X_SFENCE,""},
    {1,0,0xAE,7,F_LEG|F_MEM,X_CLFLUSH,"Mb"},{1,1,0xAE,7,F_LEG|F_MEM,X_CLFLUSH,"Mb"},{1,1,0xAE,6,F_LEG|F_MEM,X_CLFLUSH,"Mb"},
    {1,4,0xAF,NOEXT,F_LEG,X_IMUL2,"GvEv"},{1,4,0xB0,NOEXT,F_LEG|F_LOCK,X_CMPXCHG,"EbGb"},{1,4,0xB1,NOEXT,F_LEG|F_LOCK,X_CMPXCHG,"EvGv"},
    {1,4,0xB6,NOEXT,F_LEG,X_MOVZX,"GvEb"},{1,4,0xB7,NOEXT,F_LEG,X_MOVZX,"GvEw"},{1,4,0xBE,NOEXT,F_LEG,X_MOVSX,"GvEb"},{1,4,0xBF,NOEXT,F_LEG,X_MOVSX,"GvEw"},
    {1,2,0xB8,NOEXT,F_LEG,X_POPCNT,"GvEv"},{1,0,0xBC,NOEXT,F_LEG,X_BSF,"GvEv"},{1,1,0xBC,NOEXT,F_LEG,X_BSF,"GvEv"},{1,2,0xBC,NOEXT,F_LEG,X_TZCNT,"GvEv"},
    {1,0,0xBD,NOEXT,F_LEG,X_BSR,"GvEv"},{1,1,0xBD,NOEXT,F_LEG,X_BSR,"GvEv"},{1,2,0xBD,NOEXT,F_LEG,X_LZCNT,"GvEv"},
    {1,4,0xC0,NOEXT,F_LEG|F_LOCK,X_XADD,"EbGb"},{1,4,0xC1,NOEXT,F_LEG|F_LOCK,X_XADD,"EvGv"},
    {1,0,0xC7,1,F_LEG|F_LOCK|F_MEM|F_W1,X_CMPXCHG16B,"Mo"},{1,0,0xC7,1,F_LEG|F_LOCK|F_MEM|F_W0,X_CMPXCHG8B,"Mq"},
    {1,4,0xC8,NOEXT,F_LEG|F_PLUSR,X_BSWAP,"Zv"},
    {2,0,0xF0,NOEXT,F_LEG|F_MEM,X_MOVBE,"GvMv"},{2,0,0xF1,NOEXT,F_LEG|F_MEM,X_MOVBE,"MvGv"},
    {2,1,0xF0,NOEXT,F_LEG|F_MEM,X_MOVBE,"GvMv"},{2,1,0xF1,NOEXT,F_LEG|F_MEM,X_MOVBE,"MvGv"},
    {2,3,0xF0,NOEXT,F_LEG,X_CRC32,"GyEb"},{2,3,0xF1,NOEXT,F_LEG,X_CRC32,"GyEv"},
    /* BMI */
    {2,0,0xF2,NOEXT,F_VEX|F_L0,X_ANDN,"GyByEy"},{2,0,0xF7,NOEXT,F_VEX|F_L0,X_BEXTR,"GyEyBy"},{2,0,0xF5,NOEXT,F_VEX|F_L0,X_BZHI,"GyEyBy"},
    {2,0,0xF3,1,F_VEX|F_L0,X_BLSR,"ByEy"},{2,0,0xF3,2,F_VEX|F_L0,X_BLSMSK,"ByEy"},{2,0,0xF3,3,F_VEX|F_L0,X_BLSI,"ByEy"},
    {2,1,0xF7,NOEXT,F_VEX|F_L0,X_SHLX,"GyEyBy"},{2,3,0xF7,NOEXT,F_VEX|F_L0,X_SHRX,"GyEyBy"},{2,2,0xF7,NOEXT,F_VEX|F_L0,X_SARX,"GyEyBy"},
    {3,3,0xF0,NOEXT,F_VEX|F_L0,X_RORX,"GyEyIb"},{2,3,0xF6,NOEXT,F_VEX|F_L0,X_MULX,"GyByEy"},

    /* SSE/AVX moves */
    {1,0,0x10,NOEXT,0,X_MOVUPS,"VxWx"},{1,0,0x11,NOEXT,0,X_MOVUPS,"WxVx"},{1,1,0x10,NOEXT,0,X_MOVUPD,"VxWx"},{1,1,0x11,NOEXT,0,X_MOVUPD,"WxVx"},
    {1,2,0x10,NOEXT,0,X_MOVSS,"VoHoWd"},{1,2,0x11,NOEXT,0,X_MOVSS,"WdHoVo"},{1,3,0x10,NOEXT,0,X_MOVSD,"VoHoWq"},{1,3,0x11,NOEXT,0,X_MOVSD,"WqHoVo"},
    {1,0,0x12,NOEXT,F_MEM|F_L0,X_MOVLPS,"VoHoMq"},{1,0,0x12,NOEXT,F_REG|F_L0,X_MOVHLPS,"VoHoUo"},{1,0,0x13,NOEXT,F_MEM|F_L0,X_MOVLPS,"MqVo"},
    {1,1,0x12,NOEXT,F_MEM|F_L0,X_MOVLPD,"VoHoMq"},{1,1,0x13,NOEXT,F_MEM|F_L0,X_MOVLPD,"MqVo"},
    {1,0,0x16,NOEXT,F_MEM|F_L0,X_MOVHPS,"VoHoMq"},{1,0,0x16,NOEXT,F_REG|F_L0,X_MOVLHPS,"VoHoUo"},{1,0,0x17,NOEXT,F_MEM|F_L0,X_MOVHPS,"MqVo"},
    {1,1,0x16,NOEXT,F_MEM|F_L0,X_MOVHPD,"VoHoMq"},{1,1,0x17,NOEXT,F_MEM|F_L0,X_MOVHPD,"MqVo"},
    {1,2,0x12,NOEXT,0,X_MOVSLDUP,"VxWx"},{1,2,0x16,NOEXT,0,X_MOVSHDUP,"VxWx"},{1,3,0x12,NOEXT,F_L0,X_MOVDDUP,"VoWq"},{1,3,0x12,NOEXT,F_L1,X_MOVDDUP,"VxWx"},
    {1,0,0x28,NOEXT,0,X_MOVAPS,"VxWx"},{1,0,0x29,NOEXT,0,X_MOVAPS,"WxVx"},{1,1,0x28,NOEXT,0,X_MOVAPD,"VxWx"},{1,1,0x29,NOEXT,0,X_MOVAPD,"WxVx"},
    {1,0,0x2B,NOEXT,F_MEM,X_MOVNT,"MxVx"},{1,1,0x2B,NOEXT,F_MEM,X_MOVNT,"MxVx"},{1,1,0xE7,NOEXT,F_MEM,X_MOVNT,"MxVx"},{2,1,0x2A,NOEXT,F_MEM,X_MOVNT,"VxMx"},
    {1,0,0xC3,NOEXT,F_LEG|F_MEM,X_MOVNT,"MyGy"},
    {1,1,0x6F,NOEXT,0,X_MOVDQA,"VxWx"},{1,1,0x7F,NOEXT,0,X_MOVDQA,"WxVx"},{1,2,0x6F,NOEXT,0,X_MOVDQU,"VxWx"},{1,2,0x7F,NOEXT,0,X_MOVDQU,"WxVx"},
    {1,3,0xF0,NOEXT,F_MEM,X_LDDQU,"VxMx"},
    {1,1,0x6E,NOEXT,F_L0,X_MOVD,"VoEy"},{1,1,0x7E,NOEXT,F_L0,X_MOVD,"EyVo"},{1,2,0x7E,NOEXT,F_L0,X_MOVQ,"VoWq"},{1,1,0xD6,NOEXT,F_L0,X_MOVQ,"WqVo"},
    {1,0,0x50,NOEXT,F_REG,X_MOVMSKPS,"GdUx"},{1,1,0x50,NOEXT,F_REG,X_MOVMSKPD,"GdUx"},{1,1,0xD7,NOEXT,F_REG,X_PMOVMSKB,"GdUx"},
    /* FP arith */
    FP4(0x58,ADD), FP4(0x59,MUL), FP4(0x5C,SUB), FP4(0x5D,MIN), FP4(0x5E,DIV), FP4(0x5F,MAX),
    {1,0,0x51,NOEXT,0,X_SQRTPS,"VxWx"},{1,1,0x51,NOEXT,0,X_SQRTPD,"VxWx"},{1,2,0x51,NOEXT,0,X_SQRTSS,"VoHoWd"},{1,3,0x51,NOEXT,0,X_SQRTSD,"VoHoWq"},
    {1,0,0x52,NOEXT,0,X_RSQRTPS,"VxWx"},{1,2,0x52,NOEXT,0,X_RSQRTSS,"VoHoWd"},{1,0,0x53,NOEXT,0,X_RCPPS,"VxWx"},{1,2,0x53,NOEXT,0,X_RCPSS,"VoHoWd"},
    {1,0,0x54,NOEXT,0,X_ANDPS,"VxHxWx"},{1,1,0x54,NOEXT,0,X_ANDPD,"VxHxWx"},{1,0,0x55,NOEXT,0,X_ANDNPS,"VxHxWx"},{1,1,0x55,NOEXT,0,X_ANDNPD,"VxHxWx"},
    {1,0,0x56,NOEXT,0,X_ORPS,"VxHxWx"},{1,1,0x56,NOEXT,0,X_ORPD,"VxHxWx"},{1,0,0x57,NOEXT,0,X_XORPS,"VxHxWx"},{1,1,0x57,NOEXT,0,X_XORPD,"VxHxWx"},
    {1,3,0x7C,NOEXT,0,X_HADDPS,"VxHxWx"},{1,1,0x7C,NOEXT,0,X_HADDPD,"VxHxWx"},{1,3,0x7D,NOEXT,0,X_HSUBPS,"VxHxWx"},{1,1,0x7D,NOEXT,0,X_HSUBPD,"VxHxWx"},
    {1,3,0xD0,NOEXT,0,X_ADDSUBPS,"VxHxWx"},{1,1,0xD0,NOEXT,0,X_ADDSUBPD,"VxHxWx"},
    {1,0,0xC2,NOEXT,0,X_CMPPS,"VxHxWxIb"},{1,1,0xC2,NOEXT,0,X_CMPPD,"VxHxWxIb"},{1,2,0xC2,NOEXT,0,X_CMPSS,"VoHoWdIb"},{1,3,0xC2,NOEXT,0,X_CMPSD,"VoHoWqIb"},
    {1,0,0x2E,NOEXT,0,X_UCOMISS,"VoWd"},{1,1,0x2E,NOEXT,0,X_UCOMISD,"VoWq"},{1,0,0x2F,NOEXT,0,X_COMISS,"VoWd"},{1,1,0x2F,NOEXT,0,X_COMISD,"VoWq"},
    {1,0,0xC6,NOEXT,0,X_SHUFPS,"VxHxWxIb"},{1,1,0xC6,NOEXT,0,X_SHUFPD,"VxHxWxIb"},
    {1,0,0x14,NOEXT,0,X_UNPCKLPS,"VxHxWx"},{1,1,0x14,NOEXT,0,X_UNPCKLPD,"VxHxWx"},{1,0,0x15,NOEXT,0,X_UNPCKHPS,"VxHxWx"},{1,1,0x15,NOEXT,0,X_UNPCKHPD,"VxHxWx"},
    {1,2,0x2A,NOEXT,0,X_CVTSI2SS,"VoHoEy"},{1,3,0x2A,NOEXT,0,X_CVTSI2SD,"VoHoEy"},{1,2,0x2C,NOEXT,0,X_CVTTSS2SI,"GyWd"},{1,2,0x2D,NOEXT,0,X_CVTSS2SI,"GyWd"},
    {1,3,0x2C,NOEXT,0,X_CVTTSD2SI,"GyWq"},{1,3,0x2D,NOEXT,0,X_CVTSD2SI,"GyWq"},
    {1,2,0x5A,NOEXT,0,X_CVTSS2SD,"VoHoWd"},{1,3,0x5A,NOEXT,0,X_CVTSD2SS,"VoHoWq"},{1,0,0x5A,NOEXT,0,X_CVTPS2PD,"VxWh"},{1,1,0x5A,NOEXT,0,X_CVTPD2PS,"VoWx"},
    {1,0,0x5B,NOEXT,0,X_CVTDQ2PS,"VxWx"},{1,1,0x5B,NOEXT,0,X_CVTPS2DQ,"VxWx"},{1,2,0x5B,NOEXT,0,X_CVTTPS2DQ,"VxWx"},
    {1,2,0xE6,NOEXT,0,X_CVTDQ2PD,"VxWh"},{1,1,0xE6,NOEXT,0,X_CVTTPD2DQ,"VoWx"},{1,3,0xE6,NOEXT,0,X_CVTPD2DQ,"VoWx"},
    {2,1,0x13,NOEXT,F_VEX|F_W0,X_CVTPH2PS,"VxWh"},{3,1,0x1D,NOEXT,F_VEX|F_W0,X_CVTPS2PH,"WhVxIb"},
    {3,1,0x08,NOEXT,0,X_ROUNDPS,"VxWxIb"},{3,1,0x09,NOEXT,0,X_ROUNDPD,"VxWxIb"},{3,1,0x0A,NOEXT,0,X_ROUNDSS,"VoHoWdIb"},{3,1,0x0B,NOEXT,0,X_ROUNDSD,"VoHoWqIb"},
    {3,1,0x0C,NOEXT,0,X_BLENDPS,"VxHxWxIb"},{3,1,0x0D,NOEXT,0,X_BLENDPD,"VxHxWxIb"},{3,1,0x40,NOEXT,0,X_DPPS,"VxHxWxIb"},
    {3,1,0x4A,NOEXT,F_VEX|F_W0,X_BLENDVPS,"VxHxWxLx"},{3,1,0x4B,NOEXT,F_VEX|F_W0,X_BLENDVPD,"VxHxWxLx"},{3,1,0x4C,NOEXT,F_VEX|F_W0,X_PBLENDVB,"VxHxWxLx"},
    {2,1,0x14,NOEXT,F_LEG,X_BLENDVPS,"VxHxWxX0"},{2,1,0x15,NOEXT,F_LEG,X_BLENDVPD,"VxHxWxX0"},{2,1,0x10,NOEXT,F_LEG,X_PBLENDVB,"VxHxWxX0"},
    {3,1,0x21,NOEXT,F_L0,X_INSERTPS,"VoHoWdIb"},{3,1,0x17,NOEXT,F_L0,X_EXTRACTPS,"EdVoIb"},
    {1,0,0x77,NOEXT,F_VEX|F_L0,X_VZEROUPPER,""},{1,0,0x77,NOEXT,F_VEX|F_L1,X_VZEROALL,""},
    /* AVX-only permutes / broadcasts */
    {3,1,0x04,NOEXT,F_VEX|F_W0,X_VPERMILPS,"VxWxIb"},{3,1,0x05,NOEXT,F_VEX|F_W0,X_VPERMILPD,"VxWxIb"},
    {2,1,0x0C,NOEXT,F_VEX|F_W0,X_VPERMILPSV,"VxHxWx"},{2,1,0x0D,NOEXT,F_VEX|F_W0,X_VPERMILPDV,"VxHxWx"},
    {3,1,0x06,NOEXT,F_VEX|F_L1|F_W0,X_VPERM2F128,"VxHxWxIb"},{3,1,0x46,NOEXT,F_VEX|F_L1|F_W0,X_VPERM2I128,"VxHxWxIb"},
    {3,1,0x00,NOEXT,F_VEX|F_L1|F_W1,X_VPERMQ,"VxWxIb"},{3,1,0x01,NOEXT,F_VEX|F_L1|F_W1,X_VPERMPD,"VxWxIb"},
    {2,1,0x36,NOEXT,F_VEX|F_L1|F_W0,X_VPERMD,"VxHxWx"},{2,1,0x16,NOEXT,F_VEX|F_L1|F_W0,X_VPERMPS,"VxHxWx"},
    {2,1,0x18,NOEXT,F_VEX|F_W0,X_VBROADCASTSS,"VxWd"},{2,1,0x19,NOEXT,F_VEX|F_L1|F_W0,X_VBROADCASTSD,"VxWq"},
    {2,1,0x1A,NOEXT,F_VEX|F_L1|F_MEM|F_W0,X_VBROADCASTF128,"VxMo"},{2,1,0x5A,NOEXT,F_VEX|F_L1|F_MEM|F_W0,X_VBROADCASTI128,"VxMo"},
    {2,1,0x78,NOEXT,F_VEX|F_W0,X_VPBROADCASTB,"VxWb"},{2,1,0x79,NOEXT,F_VEX|F_W0,X_VPBROADCASTW,"VxWw"},
    {2,1,0x58,NOEXT,F_VEX|F_W0,X_VPBROADCASTD,"VxWd"},{2,1,0x59,NOEXT,F_VEX|F_W0,X_VPBROADCASTQ,"VxWq"},
    {3,1,0x18,NOEXT,F_VEX|F_L1|F_W0,X_VINSERTF128,"VxHxWoIb"},{3,1,0x38,NOEXT,F_VEX|F_L1|F_W0,X_VINSERTI128,"VxHxWoIb"},
    {3,1,0x19,NOEXT,F_VEX|F_L1|F_W0,X_VEXTRACTF128,"WoVxIb"},{3,1,0x39,NOEXT,F_VEX|F_L1|F_W0,X_VEXTRACTI128,"WoVxIb"},
    {2,1,0x2C,NOEXT,F_VEX|F_MEM|F_W0,X_VMASKMOVPS,"VxHxMx"},{2,1,0x2D,NOEXT,F_VEX|F_MEM|F_W0,X_VMASKMOVPD,"VxHxMx"},
    {2,1,0x2E,NOEXT,F_VEX|F_MEM|F_W0,X_VMASKMOVPS,"MxHxVx"},{2,1,0x2F,NOEXT,F_VEX|F_MEM|F_W0,X_VMASKMOVPD,"MxHxVx"},
    {2,1,0x8C,NOEXT,F_VEX|F_MEM|F_W0,X_VPMASKMOVD,"VxHxMx"},{2,1,0x8C,NOEXT,F_VEX|F_MEM|F_W1,X_VPMASKMOVQ,"VxHxMx"},
    {2,1,0x8E,NOEXT,F_VEX|F_MEM|F_W0,X_VPMASKMOVD,"MxHxVx"},{2,1,0x8E,NOEXT,F_VEX|F_MEM|F_W1,X_VPMASKMOVQ,"MxHxVx"},
    {2,1,0x0E,NOEXT,F_VEX|F_W0,X_VTESTPS,"VxWx"},{2,1,0x0F,NOEXT,F_VEX|F_W0,X_VTESTPD,"VxWx"},{2,1,0x17,NOEXT,0,X_PTEST,"VxWx"},
    /* integer SIMD */
    I3(0xFC,PADDB),I3(0xFD,PADDW),I3(0xFE,PADDD),I3(0xD4,PADDQ),I3(0xF8,PSUBB),I3(0xF9,PSUBW),I3(0xFA,PSUBD),I3(0xFB,PSUBQ),
    I3(0xEC,PADDSB),I3(0xED,PADDSW),I3(0xDC,PADDUSB),I3(0xDD,PADDUSW),I3(0xE8,PSUBSB),I3(0xE9,PSUBSW),I3(0xD8,PSUBUSB),I3(0xD9,PSUBUSW),
    I3(0x74,PCMPEQB),I3(0x75,PCMPEQW),I3(0x76,PCMPEQD),I38(0x29,PCMPEQQ),I3(0x64,PCMPGTB),I3(0x65,PCMPGTW),I3(0x66,PCMPGTD),I38(0x37,PCMPGTQ),
    I38(0x38,PMINSB),I3(0xEA,PMINSW),I38(0x39,PMINSD),I3(0xDA,PMINUB),I38(0x3A,PMINUW),I38(0x3B,PMINUD),
    I38(0x3C,PMAXSB),I3(0xEE,PMAXSW),I38(0x3D,PMAXSD),I3(0xDE,PMAXUB),I38(0x3E,PMAXUW),I38(0x3F,PMAXUD),
    I3(0xE0,PAVGB),I3(0xE3,PAVGW),I3(0xDB,PAND),I3(0xDF,PANDN),I3(0xEB,POR),I3(0xEF,PXOR),
    I3(0x60,PUNPCKLBW),I3(0x61,PUNPCKLWD),I3(0x62,PUNPCKLDQ),I3(0x6C,PUNPCKLQDQ),I3(0x68,PUNPCKHBW),I3(0x69,PUNPCKHWD),I3(0x6A,PUNPCKHDQ),I3(0x6D,PUNPCKHQDQ),
    I3(0x63,PACKSSWB),I3(0x6B,PACKSSDW),I3(0x67,PACKUSWB),I38(0x2B,PACKUSDW),I38(0x00,PSHUFB),
    {1,1,0x70,NOEXT,0,X_PSHUFD,"VxWxIb"},{1,3,0x70,NOEXT,0,X_PSHUFLW,"VxWxIb"},{1,2,0x70,NOEXT,0,X_PSHUFHW,"VxWxIb"},
    {3,1,0x0F,NOEXT,0,X_PALIGNR,"VxHxWxIb"},{3,1,0x0E,NOEXT,0,X_PBLENDW,"VxHxWxIb"},{3,1,0x02,NOEXT,F_VEX|F_W0,X_VPBLENDD,"VxHxWxIb"},
    I3(0xD5,PMULLW),I38(0x40,PMULLD),I3(0xE5,PMULHW),I3(0xE4,PMULHUW),I38(0x0B,PMULHRSW),I3(0xF4,PMULUDQ),I38(0x28,PMULDQ),I3(0xF5,PMADDWD),I38(0x04,PMADDUBSW),
    I3(0xF6,PSADBW),I38(0x08,PSIGNB),I38(0x09,PSIGNW),I38(0x0A,PSIGND),I38(0x01,PHADDW),I38(0x02,PHADDD),I38(0x05,PHSUBW),I38(0x06,PHSUBD),
    {2,1,0x1C,NOEXT,0,X_PABSB,"VxWx"},{2,1,0x1D,NOEXT,0,X_PABSW,"VxWx"},{2,1,0x1E,NOEXT,0,X_PABSD,"VxWx"},
    {2,1,0x20,NOEXT,0,X_PMOVSXBW,"VxWh"},{2,1,0x21,NOEXT,0,X_PMOVSXBD,"VxWf"},{2,1,0x22,NOEXT,0,X_PMOVSXBQ,"VxWe"},
    {2,1,0x23,NOEXT,0,X_PMOVSXWD,"VxWh"},{2,1,0x24,NOEXT,0,X_PMOVSXWQ,"VxWf"},{2,1,0x25,NOEXT,0,X_PMOVSXDQ,"VxWh"},
    {2,1,0x30,NOEXT,0,X_PMOVZXBW,"VxWh"},{2,1,0x31,NOEXT,0,X_PMOVZXBD,"VxWf"},{2,1,0x32,NOEXT,0,X_PMOVZXBQ,"VxWe"},
    {2,1,0x33,NOEXT,0,X_PMOVZXWD,"VxWh"},{2,1,0x34,NOEXT,0,X_PMOVZXWQ,"VxWf"},{2,1,0x35,NOEXT,0,X_PMOVZXDQ,"VxWh"},
    {1,1,0xF1,NOEXT,0,X_PSLLW,"VxHxWo"},{1,1,0xF2,NOEXT,0,X_PSLLD,"VxHxWo"},{1,1,0xF3,NOEXT,0,X_PSLLQ,"VxHxWo"},
    {1,1,0xD1,NOEXT,0,X_PSRLW,"VxHxWo"},{1,1,0xD2,NOEXT,0,X_PSRLD,"VxHxWo"},{1,1,0xD3,NOEXT,0,X_PSRLQ,"VxHxWo"},
    {1,1,0xE1,NOEXT,0,X_PSRAW,"VxHxWo"},{1,1,0xE2,NOEXT,0,X_PSRAD,"VxHxWo"},
    {1,1,0x71,6,F_REG,X_PSLLW,"HxUxIb"},{1,1,0x72,6,F_REG,X_PSLLD,"HxUxIb"},{1,1,0x73,6,F_REG,X_PSLLQ,"HxUxIb"},
    {1,1,0x71,2,F_REG,X_PSRLW,"HxUxIb"},{1,1,0x72,2,F_REG,X_PSRLD,"HxUxIb"},{1,1,0x73,2,F_REG,X_PSRLQ,"HxUxIb"},
    {1,1,0x71,4,F_REG,X_PSRAW,"HxUxIb"},{1,1,0x72,4,F_REG,X_PSRAD,"HxUxIb"},{1,1,0x73,7,F_REG,X_PSLLDQ,"HxUxIb"},{1,1,0x73,3,F_REG,X_PSRLDQ,"HxUxIb"},
    {2,1,0x47,NOEXT,F_VEX|F_W0,X_VPSLLVD,"VxHxWx"},{2,1,0x47,NOEXT,F_VEX|F_W1,X_VPSLLVQ,"VxHxWx"},{2,1,0x45,NOEXT,F_VEX|F_W0,X_VPSRLVD,"VxHxWx"},
    {2,1,0x45,NOEXT,F_VEX|F_W1,X_VPSRLVQ,"VxHxWx"},{2,1,0x46,NOEXT,F_VEX|F_W0,X_VPSRAVD,"VxHxWx"},
    {3,1,0x14,NOEXT,F_L0,X_PEXTRB,"EbVoIb"},{3,1,0x15,NOEXT,F_L0,X_PEXTRW,"EwVoIb"},{1,1,0xC5,NOEXT,F_L0|F_REG,X_PEXTRW,"GdUoIb"},{3,1,0x16,NOEXT,F_L0,X_PEXTRD,"EyVoIb"},
    {3,1,0x20,NOEXT,F_L0,X_PINSRB,"VoHoEbIb"},{1,1,0xC4,NOEXT,F_L0,X_PINSRW,"VoHoEwIb"},{3,1,0x22,NOEXT,F_L0,X_PINSRD,"VoHoEyIb"},
    {3,1,0x60,NOEXT,F_L0,X_PCMPESTRM,"VoWoIb"},{3,1,0x61,NOEXT,F_L0,X_PCMPESTRI,"VoWoIb"},{3,1,0x62,NOEXT,F_L0,X_PCMPISTRM,"VoWoIb"},{3,1,0x63,NOEXT,F_L0,X_PCMPISTRI,"VoWoIb"},
    {2,1,0x41,NOEXT,F_L0,X_PHMINPOSUW,"VoWo"},
    {1,3,0x78,NOEXT,F_LEG|F_REG,X_INSERTQ,"VoUoIw"},{1,1,0x78,0,F_LEG|F_REG,X_EXTRQ,"UoIw"},
    {2,1,0xDB,NOEXT,F_L0,X_AESIMC,"VoWo"},{2,1,0xDC,NOEXT,F_L0,X_AESENC,"VoHoWo"},{2,1,0xDD,NOEXT,F_L0,X_AESENCLAST,"VoHoWo"},{2,1,0xDE,NOEXT,F_L0,X_AESDEC,"VoHoWo"},{2,1,0xDF,NOEXT,F_L0,X_AESDECLAST,"VoHoWo"},
};
#define NROWS (sizeof rows / sizeof rows[0])

static uint16_t head[4][256], chain[NROWS + 1]; /* 1-based */
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void add_row(unsigned i, unsigned opc) {
    uint16_t *p = &head[rows[i].map][opc];
    while (*p) p = &chain[*p];
    *p = (uint16_t)(i + 1);
}
static void init_tables(void) {
    for (unsigned i = 0; i < NROWS; i++) {
        /* +r and cc rows occupy several opcodes: expanded at lookup through canon() */
        add_row(i, rows[i].opc);
    }
}
/* Canonical opcode for +r / cc families. */
static unsigned canon(unsigned map, unsigned op) {
    if (map == 0) {
        if (op >= 0x50 && op <= 0x57) return 0x50;
        if (op >= 0x58 && op <= 0x5F) return 0x58;
        if (op >= 0x70 && op <= 0x7F) return 0x70;
        if (op >= 0x90 && op <= 0x97) return 0x90;
        if (op >= 0xB0 && op <= 0xB7) return 0xB0;
        if (op >= 0xB8 && op <= 0xBF) return 0xB8;
    } else if (map == 1) {
        if (op >= 0x40 && op <= 0x4F) return 0x40;
        if (op >= 0x80 && op <= 0x8F) return 0x80;
        if (op >= 0x90 && op <= 0x9F) return 0x90;
        if (op >= 0xC8 && op <= 0xCF) return 0xC8;
        if (op >= 0x18 && op <= 0x18) return 0x18;
    }
    return op;
}

typedef struct { const uint8_t *p; size_t n, i; int trunc; } cur;
static inline uint8_t u8(cur *c) {
    if (c->i >= c->n || c->i >= 15) { c->trunc = (c->i >= 15) ? 2 : 1; return 0; }
    return c->p[c->i++];
}
static int64_t simm(cur *c, int n) {
    uint64_t v = 0;
    for (int k = 0; k < n; k++) v |= (uint64_t)u8(c) << (8 * k);
    int s = 64 - 8 * n;
    return s ? (int64_t)(v << s) >> s : (int64_t)v;
}

int x86_decode(const uint8_t *code, size_t avail, uint64_t rip, x86_insn *in) {
    pthread_once(&once, init_tables);
    memset(in, 0, sizeof *in);
    in->rip = rip; in->base = in->index = X86_NOREG;
    cur c = { code, avail, 0, 0 };
    unsigned rex = 0, p66 = 0, rep = 0, map = 0, b, R = 0, Xb = 0, B = 0, vvvv = 0, pp;
    int vex = 0;
    const row *r = NULL;
    int status = DEC_UNKNOWN;
    for (;;) {
        b = u8(&c);
        if (c.trunc) goto trunc;
        if (b == 0x66) { p66 = 1; rex = 0; }
        else if (b == 0xF0) { in->lock = 1; rex = 0; }
        else if (b == 0xF2 || b == 0xF3) { rep = b; rex = 0; }
        else if (b == 0x64) { in->seg = 4; rex = 0; }
        else if (b == 0x65) { in->seg = 5; rex = 0; }
        else if (b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26) rex = 0;
        else if (b == 0x67) { in->addr32 = 1; rex = 0; }
        else if ((b & 0xF0) == 0x40) rex = b;
        else break;
    }
    if (b == 0xC5 || b == 0xC4) {
        if (rex || p66 || rep || in->lock) { status = in->lock ? DEC_BADLOCK : DEC_UNKNOWN; goto fail; }
        unsigned v1 = u8(&c), v2;
        R = !(v1 & 0x80);
        if (b == 0xC5) { map = 1; v2 = v1; in->W = 0; }
        else { Xb = !(v1 & 0x40); B = !(v1 & 0x20); map = v1 & 31; v2 = u8(&c); in->W = v2 >> 7; }
        if (c.trunc) goto trunc;
        if (map < 1 || map > 3) goto fail;
        vvvv = (~v2 >> 3) & 15; in->L = (v2 >> 2) & 1; pp = v2 & 3;
        vex = 1;
        b = u8(&c);
    } else {
        in->W = (rex >> 3) & 1; R = (rex >> 2) & 1; Xb = (rex >> 1) & 1; B = rex & 1;
        if (b == 0x0F) {
            map = 1; b = u8(&c);
            if (!c.trunc && b == 0x38) { map = 2; b = u8(&c); }
            else if (!c.trunc && b == 0x3A) { map = 3; b = u8(&c); }
        }
        pp = rep == 0xF3 ? PP_F3 : rep == 0xF2 ? PP_F2 : p66 ? PP_66 : PP_NONE;
    }
    if (c.trunc) goto trunc;
    in->vex = (uint8_t)vex;
    {
        unsigned co = vex ? b : canon(map, b);
        int need_modrm_avail = c.i < c.n;
        unsigned modrm = need_modrm_avail ? c.p[c.i] : 0;
        int any_row = 0;
        for (unsigned k = head[map][co]; k; k = chain[k]) {
            const row *q = &rows[k - 1];
            if (vex ? (q->flags & F_LEG) : (q->flags & F_VEX)) continue;
            if (q->pp != PP_ANY && q->pp != pp) continue;
            if ((q->flags & F_W0) && in->W) continue;
            if ((q->flags & F_W1) && !in->W) continue;
            if ((q->flags & F_L0) && vex && in->L) continue;
            if ((q->flags & F_L1) && !in->L) continue;
            int needs = q->ext != NOEXT || (q->flags & (F_MEM | F_REG));
            if (needs) {
                any_row = 1;
                if (!need_modrm_avail) continue;
                if (q->ext != NOEXT && ((modrm >> 3) & 7) != q->ext) continue;
                if ((q->flags & F_MEM) && modrm >= 0xC0) continue;
                if ((q->flags & F_REG) && modrm < 0xC0) continue;
            }
            r = q; break;
        }
        if (!r && any_row && !need_modrm_avail) goto trunc;
    }
    if (!r) goto fail;
    in->op = r->op;
    in->opsize = in->W || (r->flags & F_F64) ? 8 : p66 ? 2 : (r->flags & F_D64) ? 8 : 4;
    if (r->flags & F_CC) in->cc = b & 15;
    /* 90 = NOP, F3 90 = PAUSE */
    if (!vex && map == 0 && b == 0x90 && !B) { in->op = rep == 0xF3 ? X_PAUSE : X_NOP; goto done; }
    /* 0F 01 D0 XGETBV / F9 RDTSCP handled below (no row); VEX.L with scalar is ignored */
    {
        unsigned mod = 0, reg = 0, rm = 0;
        int have = 0;
        const char *t = r->t;
        for (const char *q = t; *q; q += 2) if (strchr("EGMRVWU", *q)) have = 1;
        if (r->ext != NOEXT || (r->flags & (F_MEM | F_REG))) have = 1;
        if (have) {
            unsigned m = u8(&c);
            if (c.trunc) goto trunc;
            mod = m >> 6; reg = ((m >> 3) & 7) | (R << 3); rm = (m & 7);
            if (mod == 3) rm |= B << 3;
            else {
                in->has_mem = 1;
                if (rm == 4) {
                    unsigned s = u8(&c);
                    in->scale = s >> 6;
                    unsigned ix = ((s >> 3) & 7) | (Xb << 3), bs = s & 7;
                    in->index = ix == 4 ? X86_NOREG : (uint8_t)ix;
                    if (bs == 5 && mod == 0) in->disp = simm(&c, 4);
                    else in->base = (uint8_t)(bs | (B << 3));
                } else if (rm == 5 && mod == 0) { in->riprel = 1; in->disp = simm(&c, 4); }
                else in->base = (uint8_t)(rm | (B << 3));
                if (mod == 1) in->disp = simm(&c, 1);
                else if (mod == 2) in->disp = simm(&c, 4);
                if (c.trunc) goto trunc;
            }
        }
        for (; *t; t += 2) {
            char k = t[0], s = t[1];
            x86_operand *o = &in->o[in->nops++];
            unsigned sz = 0, full = vex && in->L ? 32 : 16;
            switch (s) {
            case 'b': sz = 1; break; case 'w': sz = 2; break; case 'd': sz = 4; break; case 'q': sz = 8; break;
            case 'o': sz = 16; break; case 'x': sz = full; break; case 'h': sz = full / 2; break; case 'f': sz = full / 4; break;
            case 'e': sz = full / 8; break; case 'v': sz = in->opsize; break; case 'y': sz = in->W ? 8 : 4; break;
            default: break;
            }
            switch (k) {
            case 'E': case 'M': case 'R':
                if (k == 'M' && mod == 3) goto fail;
                if (mod != 3) { o->kind = O_MEM; o->size = (uint8_t)sz; }
                else {
                    o->kind = O_GPR; o->reg = (uint8_t)rm; o->size = (uint8_t)sz;
                    if (sz == 1 && !rex && !vex && rm >= 4 && rm < 8) { o->reg = (uint8_t)(rm - 4); o->high8 = 1; }
                }
                break;
            case 'G': o->kind = O_GPR; o->reg = (uint8_t)reg; o->size = (uint8_t)sz;
                if (sz == 1 && !rex && reg >= 4 && reg < 8) { o->reg = (uint8_t)(reg - 4); o->high8 = 1; }
                break;
            case 'Z': o->kind = O_GPR; o->reg = (uint8_t)((b & 7) | (B << 3)); o->size = (uint8_t)sz;
                if (sz == 1 && !rex && o->reg >= 4) { o->reg = (uint8_t)(o->reg - 4); o->high8 = 1; }
                break;
            case 'A': o->kind = O_GPR; o->reg = 0; o->size = (uint8_t)sz; break;
            case 'B': o->kind = O_GPR; o->reg = (uint8_t)vvvv; o->size = (uint8_t)sz; break;
            case 'C': o->kind = O_GPR; o->reg = 1; o->size = 1; break;
            case 'N': o->kind = O_IMM; in->imm = 1; break;
            case 'V': o->kind = O_VEC; o->reg = (uint8_t)reg; o->size = sz == 32 ? 32 : 16; break;
            case 'H': o->kind = O_VEC; o->reg = (uint8_t)(vex ? vvvv : strchr(r->t, 'V') ? reg : rm); o->size = sz == 32 ? 32 : 16; break;
            case 'W': case 'U':
                if (mod != 3) { o->kind = O_MEM; o->size = (uint8_t)sz; }
                else { o->kind = O_VEC; o->reg = (uint8_t)rm; o->size = sz == 32 ? 32 : 16; }
                break;
            case 'L': { unsigned v = u8(&c); o->kind = O_VEC; o->reg = (uint8_t)(v >> 4); o->size = (uint8_t)full; break; }
            case 'X': o->kind = O_VEC; o->reg = 0; o->size = 16; break;
            case 'I':
                o->kind = O_IMM;
                if (s == 'b') in->imm = (uint8_t)simm(&c, 1);
                else if (s == 's') in->imm = simm(&c, 1);
                else if (s == 'w') in->imm = (uint16_t)simm(&c, 2);
                else if (s == 'z') in->imm = simm(&c, in->opsize == 2 ? 2 : 4);
                else in->imm = simm(&c, in->opsize);
                if (c.trunc) goto trunc;
                break;
            case 'J': o->kind = O_IMM; in->imm = simm(&c, s == 'b' ? 1 : 4); break;
            case 'b': o->kind = O_NONE; in->opsize = 1; in->nops--; break;
            case 'v': o->kind = O_NONE; in->nops--; break;
            default: goto fail;
            }
        }
        if (c.trunc) goto trunc;
        /* byte-template ops report opsize 1 */
        if (r->t[0] && r->t[1] == 'b' && strchr("EGZA", r->t[0]) && r->op != X_SETCC && !vex && map < 2) in->opsize = 1;
        if (r->op == X_SETCC) in->opsize = 1;
        if (in->riprel) in->disp += (int64_t)(rip + c.i);
        if (r->op == X_JMP || r->op == X_JCC || r->op == X_CALL || r->op == X_JRCXZ) in->imm += (int64_t)(rip + c.i);
    }
    /* VEX.vvvv must be unused (1111b) when no H/B operand */
    if (vex && vvvv && !strchr(r->t, 'H') && !strchr(r->t, 'B')) goto fail;
    if (vex && (r->op == X_MOVSS || r->op == X_MOVSD) && in->has_mem && vvvv) goto fail;
done:
    if (in->lock) {
        int ok = (r->flags & F_LOCK) && in->nops && in->o[0].kind == O_MEM;
        if (!ok) { status = DEC_BADLOCK; goto fail; }
    }
    if (rep && pp != PP_NONE && (r->flags & F_REPOK)) in->rep = (uint8_t)rep;
    in->len = (uint8_t)c.i;
    return DEC_OK;
trunc:
    in->op = X_INVALID;
    if (c.trunc == 2) { in->len = 15; return DEC_UNKNOWN; }
    in->len = (uint8_t)(avail < 15 ? avail : 15);
    return DEC_TRUNCATED;
fail:
    if (vex && map == 0) map = 1;
    /* FMA3 family: VEX.66.0F38 96..BF, regular encoding */
    if (vex && map == 2 && pp == 1 && b >= 0x96 && b <= 0xBF && (b & 15) >= 6 && !r) {
        unsigned lo = b & 15;
        in->op = X_FMA; in->fma_form = (uint8_t)((b >> 4) - 9); in->fma_dbl = in->W;
        in->fma_scalar = lo >= 8 && (lo & 1);
        in->fma_op = lo == 6 ? 4 : lo == 7 ? 5 : (uint8_t)((lo - 8) >> 1);
        unsigned m = u8(&c);
        if (c.trunc) goto trunc;
        unsigned mod = m >> 6, rm = m & 7, full = in->L ? 32 : 16;
        if (in->fma_scalar) full = in->W ? 8 : 4;
        unsigned rs = full == 32 ? 32 : 16;
        in->nops = 3;
        in->o[0] = (x86_operand){ O_VEC, (uint8_t)(((m >> 3) & 7) | (R << 3)), (uint8_t)rs, 0 };
        in->o[1] = (x86_operand){ O_VEC, (uint8_t)vvvv, (uint8_t)rs, 0 };
        if (mod == 3) in->o[2] = (x86_operand){ O_VEC, (uint8_t)(rm | (B << 3)), (uint8_t)rs, 0 };
        else {
            in->has_mem = 1; in->o[2] = (x86_operand){ O_MEM, 0, (uint8_t)full, 0 };
            if (rm == 4) {
                unsigned s = u8(&c), ix = ((s >> 3) & 7) | (Xb << 3), bs = s & 7;
                in->scale = s >> 6; in->index = ix == 4 ? X86_NOREG : (uint8_t)ix;
                if (bs == 5 && mod == 0) in->disp = simm(&c, 4); else in->base = (uint8_t)(bs | (B << 3));
            } else if (rm == 5 && mod == 0) { in->riprel = 1; in->disp = simm(&c, 4); }
            else in->base = (uint8_t)(rm | (B << 3));
            if (mod == 1) in->disp = simm(&c, 1); else if (mod == 2) in->disp = simm(&c, 4);
            if (c.trunc) goto trunc;
            if (in->riprel) in->disp += (int64_t)(rip + c.i);
        }
        in->len = (uint8_t)c.i;
        return DEC_OK;
    }
    /* 0F 01 D0 / F9 */
    if (!vex && map == 1 && b == 0x01 && !r && !in->lock) {
        if (c.i >= c.n) { c.trunc = 1; goto trunc; }
        unsigned m = c.p[c.i];
        if (m == 0xD0 && pp == PP_NONE) { c.i++; in->op = X_XGETBV; in->len = (uint8_t)c.i; return DEC_OK; }
        if (m == 0xFA && pp == PP_NONE) { c.i++; in->op = X_NOP; in->len = (uint8_t)c.i; return DEC_OK; }   /* MONITORX: arming is optional, MWAITX may wake any time */
        if (m == 0xFB && pp == PP_NONE) { c.i++; in->op = X_PAUSE; in->len = (uint8_t)c.i; return DEC_OK; } /* MWAITX */
        if (m == 0xFC && pp == PP_NONE) { c.i++; in->op = X_CLZERO; in->len = (uint8_t)c.i; return DEC_OK; } /* CLZERO (AMD Zen2) */
        if (m == 0xF9) { c.i++; in->op = X_RDTSCP; in->len = (uint8_t)c.i; return DEC_OK; }
    }
    in->op = X_INVALID; in->nops = 0;
    in->len = (uint8_t)(avail < 15 ? avail : 15);
    if (in->len == 0) in->len = 1;
    return status;
}
