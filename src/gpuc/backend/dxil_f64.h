// No include guard: included by whoever has defined the F64_ steps.
// v_add_f64 and v_cvt_f32_f64 in whole numbers, bit for bit g_add_f64 and g_f64_to_f32 of compile/prelude.metal (round to nearest even), without a branch.
// Written once: dxil_emit.c gives the steps below as DXIL, tests/unit/test_dxil_f64.c as C, which compares them with the processor's own doubles.
// Q = 64-bit value, I = 32-bit value, B = condition. Shifts of Q take a Q below 64.
static F64_Q F64_FN(AddF64)(F64_CTX F64_Q a, F64_Q b) {
  const F64_Q mag = QK(0x7fffffffffffffffull), inf = QK(0x7ff0000000000000ull), frac = QK(0x000fffffffffffffull);
  F64_B sw = QLT(QAND(a, mag), QAND(b, mag));                     // x is the larger one: a special value among the two is x
  F64_Q x = QSEL(sw, b, a), y = QSEL(sw, a, b), xm = QAND(x, mag), ym = QAND(y, mag);
  F64_B opp = QNE(QSHR(QXOR(x, y), QK(63)), QK(0));
  F64_Q ex = QSHR(xm, QK(52)), ey = QSHR(ym, QK(52));
  F64_Q mx = QSHL(QOR(QAND(x, frac), QSEL(QNE(ex, QK(0)), QK(1ull << 52), QK(0))), QK(3));
  F64_Q my = QSHL(QOR(QAND(y, frac), QSEL(QNE(ey, QK(0)), QK(1ull << 52), QK(0))), QK(3));
  F64_Q e = QSEL(QNE(ex, QK(0)), ex, QK(1)), d = QSUB(e, QSEL(QNE(ey, QK(0)), ey, QK(1)));
  d = QSEL(QLT(d, QK(63)), d, QK(63));
  F64_Q ys = QSHR(my, d);
  ys = QOR(ys, QSEL(QNE(QSHL(ys, d), my), QK(1), QK(0)));         // what falls out stays as one sticky bit
  F64_Q m = QSEL(opp, QSUB(mx, ys), QADD(mx, ys));
  F64_B none = BAND(opp, QEQ(m, QK(0)));
  F64_B over = QGE(m, QK(1ull << 56));
  m = QSEL(over, QOR(QSHR(m, QK(1)), QAND(m, QK(1))), m);
  e = QSEL(over, QADD(e, QK(1)), e);
  // leading zeros below bit 55, not further than exponent 1. m is 0 or below 2^56 here.
  F64_I hi = QHI(m), lo = QLO(m);
  F64_I lz = ISEL(INE(hi, IK(0)), ISUB(ICLZ(hi), IK(8)), IADD(ICLZ(lo), IK(24)));
  lz = ISEL(QEQ(m, QK(0)), IK(0), lz);
  F64_Q sh = QOFI(lz), room = QSUB(e, QK(1));
  sh = QSEL(QLT(sh, room), sh, room);
  sh = QAND(sh, QK(63));
  m = QSHL(m, sh); e = QSUB(e, sh);
  F64_Q rem = QAND(m, QK(7)); m = QSHR(m, QK(3));
  F64_B up = QGT(QADD(rem, QAND(m, QK(1))), QK(4));               // over a half, or a half and odd
  m = QADD(m, QSEL(up, QK(1), QK(0)));
  F64_Q r = QADD(QSHL(QSUB(e, QK(1)), QK(52)), m);                // the hidden bit adds the last 1 to the exponent, a carry the next
  r = QSEL(QLT(r, inf), r, inf);
  r = QSEL(none, QK(0), QOR(r, QAND(x, QK(1ull << 63))));
  F64_B nan = BOR(QGT(xm, inf), BAND(QEQ(ym, inf), opp));
  return QSEL(QLT(xm, inf), r, QSEL(nan, QK(0x7ff8000000000000ull), x));
}
static F64_I F64_FN(F64ToF32)(F64_CTX F64_Q u, int keep) {
  const F64_Q frac = QAND(u, QK(0x000fffffffffffffull));
  F64_I s = IAND(QHI(u), IK(0x80000000u)), e64 = IAND(ISHR(QHI(u), IK(20)), IK(0x7ffu));
  F64_B norm = IGT(e64, IK(896));                                 // the result is a normal number
  F64_I dn = ISUB(IK(897), e64);                                  // else its steps below the smallest one
  dn = ISEL(norm, IK(0), ISEL(ILT(dn, IK(26)), dn, IK(26)));
  F64_Q sig = QOR(frac, QK(1ull << 52)), sh = QOFI(IADD(dn, IK(29)));
  F64_Q q = QSHR(sig, sh), rem = QSUB(sig, QSHL(q, sh)), half_ = QSHL(QK(1), QSUB(sh, QK(1)));
  F64_B up = QGT(QADD(rem, QAND(q, QK(1))), half_);
  F64_I r = IADD(IADD(QLO(q), ISEL(up, IK(1), IK(0))), ISHL(ISEL(norm, ISUB(e64, IK(897)), IK(0)), IK(23)));
  if (!keep) r = ISEL(ILT(r, IK(0x00800000u)), IK(0), r);
  r = ISEL(IGT(e64, IK(1150)), IK(0x7f800000u), r);
  r = ISEL(BAND(IEQ(e64, IK(0x7ffu)), QNE(frac, QK(0))), IK(0x7fc00000u), r);
  return IOR(s, r);
}
