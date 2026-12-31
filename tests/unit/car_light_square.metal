r = r0;
{
const float w_ = r0.pos.w, z_ = r0.pos.z;
const float2 h_ = float2(as_type<float>(env.group_base[2]), as_type<float>(env.dispatch[2])), a_ = r0.pos.xy, b_ = r1.pos.xy, c_ = r2.pos.xy;
const float ab_ = distance_squared(a_, b_), bc_ = distance_squared(b_, c_), ca_ = distance_squared(c_, a_);
const uint q_ = bc_ >= max(ab_, ca_) ? 0u : ca_ >= ab_ ? 1u : 2u;
const float2 Q_ = q_ == 0u ? a_ : q_ == 1u ? b_ : c_, S_ = q_ == 0u ? b_ : a_, T_ = q_ == 2u ? b_ : c_;
const bool s_x_ = abs(S_.x - Q_.x) > abs(S_.y - Q_.y);
const float2 far_ = float2(s_x_ ? S_.x : T_.x, s_x_ ? T_.y : S_.y), turn_ = select(float2(-1.0f), float2(1.0f), far_ > Q_);
r.pos = float4(0.0f, 0.0f, 0.0f, 1.0f);
if (w_ > 0.0f && all(far_ != Q_) && !((env.group_base[0] & 8u) != 0u && !(z_ >= 0.0f && z_ <= w_))) {
  const float2 p_ = turn_ * (Q_ / w_ + 1.0f) / (2.0f * h_), L_ = abs(far_ - Q_) / w_ / (2.0f * h_), o_ = floor(p_), e_ = p_ - o_, n_px_ = floor(e_ + L_);
  const float2 N_ = n_px_ + 0.5f, t_ = 1.0f / (n_px_ + 2.0f);
  const float C_ = L_.x * L_.y + e_.x * L_.y + e_.y * L_.x;
  float2 v_;
  if (at == q_) { v_.x = -(N_.x * t_.x + N_.y) * t_.y / (1.0f - t_.x * t_.y); v_.y = (v_.x - N_.x) * t_.x; }
  else if ((at == (q_ == 0u ? 1u : 0u)) == s_x_) { v_.x = (C_ + N_.x * t_.x * L_.x) / (L_.y + t_.x * L_.x); v_.y = (v_.x - N_.x) * t_.x; }
  else { v_.y = (C_ + N_.y * t_.y * L_.y) / (L_.x + t_.y * L_.y); v_.x = (v_.y - N_.y) * t_.y; }
  r.pos = float4((turn_ * (o_ + 0.5f + v_) * 2.0f * h_ - 1.0f) * w_, z_, w_);
}
}
