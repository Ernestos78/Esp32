// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <stdlib.h>
#include <algorithm>

enum class Expr : uint8_t {
  NEUTRAL = 0,
  HAPPY,
  SAD,
  THINK,
  ANGRY,
  SLEEPY,
  LOVE,
  SURPRISED,
  WINK
};

inline Expr exprFromName(const char *name) {
  if (!name || !name[0]) return Expr::NEUTRAL;
  if (strcasecmp(name, "happy") == 0)     return Expr::HAPPY;
  if (strcasecmp(name, "sad") == 0)       return Expr::SAD;
  if (strcasecmp(name, "think") == 0)     return Expr::THINK;
  if (strcasecmp(name, "angry") == 0)     return Expr::ANGRY;
  if (strcasecmp(name, "sleepy") == 0)    return Expr::SLEEPY;
  if (strcasecmp(name, "love") == 0)      return Expr::LOVE;
  if (strcasecmp(name, "surprised") == 0) return Expr::SURPRISED;
  if (strcasecmp(name, "wink") == 0)      return Expr::WINK;
  return Expr::NEUTRAL;
}

template <typename G>
class Eyes {
public:
  explicit Eyes(G &gfx, int defaultRadius = 7) : g_(gfx), defaultR_(defaultRadius) {
    applyTarget(Expr::NEUTRAL, cur_);
    applyTarget(Expr::NEUTRAL, tgt_);
  }

  void setExpression(Expr e) {
    if (e != expr_) {
      expr_ = e;
      if (e == Expr::HAPPY) bounce_ = 1.0f;
    }
  }

  void setCompact(bool compact) { compact_ = compact; }
  void setListening(bool listen) { listening_ = listen; }

  void confused() { confusedUntil_ = lastNow_ + 900u; }

  void lookAt(float x, float y) {
    gazeReqX_ = std::max(-1.0f, std::min(1.0f, x));
    gazeReqY_ = std::max(-1.0f, std::min(1.0f, y));
    gazeReqUntil_ = lastNow_ + 4000u;
  }

  void tick(uint32_t nowMs) {
    if (lastNow_ == 0u) {
      lastNow_ = nowMs;
      nextBlink_ = nowMs + 2600u;
      nextSaccade_ = nowMs + 1800u;
    }
    uint32_t dtMs = nowMs - lastNow_;
    if (dtMs > 120u) dtMs = 120u;
    lastNow_ = nowMs;
    float dt = (float)dtMs / 1000.0f;
    float k = std::min(1.0f, dt * 11.0f);

    applyTarget(expr_, tgt_);
    if (compact_) {
      for (int i = 0; i < 2; i++) {
        tgt_.eye[i].w *= 0.80f;
        tgt_.eye[i].h *= 0.70f;
        tgt_.eye[i].yoff -= 8.0f;
      }
      tgt_.mouthW = 0.0f;
    }

    // Smooth pose interpolation
    for (int i = 0; i < 2; i++) {
      EyeP &c = cur_.eye[i];
      const EyeP &t = tgt_.eye[i];
      c.w     += (t.w     - c.w)     * k;
      c.h     += (t.h     - c.h)     * k;
      c.r     += (t.r     - c.r)     * k;
      c.lid   += (t.lid   - c.lid)   * k;
      c.slope += (t.slope - c.slope) * k;
      c.cheek += (t.cheek - c.cheek) * k;
      c.yoff  += (t.yoff  - c.yoff)  * k;
      c.heart += (t.heart - c.heart) * k;
    }
    cur_.mouthW += (tgt_.mouthW - cur_.mouthW) * k;
    cur_.mouthC += (tgt_.mouthC - cur_.mouthC) * k;
    cur_.mouthO += (tgt_.mouthO - cur_.mouthO) * k;

    // Gaze target (camera presence or idle saccade or think look-up)
    float tx = 0.0f, ty = 0.0f;
    if (nowMs < gazeReqUntil_) {
      tx = gazeReqX_;
      ty = gazeReqY_;
    } else if (expr_ == Expr::THINK) {
      tx = 0.75f;
      ty = -0.65f;
    } else {
      if (nowMs >= nextSaccade_) {
        nextSaccade_ = nowMs + 1400u + (rng() % 2800u);
        if ((rng() % 10u) < 3u) {
          idleGX_ = 0.0f;
          idleGY_ = 0.0f;
        } else {
          idleGX_ = ((float)(rng() % 200u) / 100.0f - 1.0f) * 0.75f;
          idleGY_ = ((float)(rng() % 200u) / 100.0f - 1.0f) * 0.35f;
        }
      }
      tx = idleGX_;
      ty = idleGY_;
    }
    float gk = std::min(1.0f, dt * 8.5f);
    gazeX_ += (tx - gazeX_) * gk;
    gazeY_ += (ty - gazeY_) * gk;

    // Natural blinking (with occasional double blink)
    if (nowMs >= nextBlink_) {
      blinkTarget_ = 1.0f;
      blinkStart_ = nowMs;
      if (!doubleBlink_ && (rng() % 100u) < 18u) {
        doubleBlink_ = true;
        nextBlink_ = nowMs + 280u;
      } else {
        doubleBlink_ = false;
        nextBlink_ = nowMs + 2200u + (rng() % 3800u);
      }
    }
    if (nowMs - blinkStart_ > (expr_ == Expr::SLEEPY ? 520u : 110u)) {
      blinkTarget_ = 0.0f;
    }
    float bk = std::min(1.0f, dt * (blinkTarget_ > blink_ ? 24.0f : 15.0f));
    blink_ += (blinkTarget_ - blink_) * bk;

    if (bounce_ > 0.0f) bounce_ = std::max(0.0f, bounce_ - dt * 2.2f);
  }

  void render() {
    g_.clear();
    float tSec = (float)lastNow_ * 0.001f;
    float breath = sinf(tSec * 2.1f) * (expr_ == Expr::SLEEPY ? 1.8f : 0.8f);
    float ex = gazeX_ * 9.0f;
    float ey = gazeY_ * 4.5f;
    float shakeX = 0.0f;
    if (lastNow_ < confusedUntil_) {
      shakeX = sinf(tSec * 36.0f) * 5.0f;
    } else if (expr_ == Expr::ANGRY) {
      shakeX = ((int)(rng() % 3u) - 1) * 0.7f;
    }
    float bounceY = bounce_ > 0.0f ? -sinf(bounce_ * 3.14159f) * 2.5f : 0.0f;

    for (int i = 0; i < 2; i++) {
      const EyeP &p = cur_.eye[i];
      int cx = (int)lroundf((i == 0 ? 38.0f : 90.0f) + ex + shakeX);
      int cy = (int)lroundf(29.0f + p.yoff + ey * 0.8f + bounceY);

      if (p.heart > 0.45f) {
        drawHeart(cx, cy, (int)lroundf(8.0f + 1.2f * sinf(tSec * 10.0f)));
        continue;
      }

      float fullH = p.h + breath;
      fullH *= (1.0f + 0.12f * gazeX_ * (i == 1 ? 1.0f : -1.0f));
      int w = std::max(6, (int)lroundf(p.w));
      int h = std::max(2, (int)lroundf(fullH * (1.0f - 0.90f * blink_)));
      int r = (int)lroundf(p.r * (h < (int)fullH && fullH > 1.0f ? (float)h / fullH : 1.0f));
      r = std::max(0, std::min(r, std::min(w / 2, h / 2)));

      int x = cx - w / 2;
      int y = cy - h / 2;
      g_.color(1);
      g_.rbox(x, y, w, h, r);

      // Slanted top eyelids (sad / angry / sleepy / think)
      g_.color(0);
      float lid = p.lid * fullH;
      if (lid > 0.8f && h > 6) {
        float slope = p.slope * 0.24f * (float)w * 0.5f;
        int inn = (i == 0) ? 1 : -1;
        int aL = std::max(0, (int)lroundf(lid + (inn == -1 ? slope : -slope)));
        int aR = std::max(0, (int)lroundf(lid + (inn == 1 ? slope : -slope)));
        g_.tri(x - 1, y - 1, x + w + 1, y - 1, x + w + 1, y + aR);
        g_.tri(x - 1, y - 1, x + w + 1, y + aR, x - 1, y + aL);
      }

      // Happy cheek cutout
      if (p.cheek > 0.08f && h > 6) {
        int rad = (int)lroundf((float)w * 0.82f);
        int cutY = y + h + rad - (int)lroundf(p.cheek * (float)h * 0.92f);
        g_.disc(cx, cutY, rad);
      }

      // Catchlight highlight
      if (h > 18 && p.lid < 0.20f && p.cheek < 0.10f && blink_ < 0.20f && expr_ != Expr::SLEEPY) {
        int sx = x + w / 4 - (int)lroundf(gazeX_ * 2.0f);
        int sy = y + h / 4 - (int)lroundf(gazeY_ * 1.5f);
        g_.rbox(sx, sy, 4, 4, 1);
      }
    }

    // Subtle mouth when not showing subtitles
    if (!compact_ && cur_.mouthW > 3.0f) {
      int mx = (int)lroundf(64.0f + ex * 0.45f + shakeX * 0.5f);
      int my = (int)lroundf(54.0f + breath * 0.5f + ey * 0.25f);
      g_.color(1);
      if (cur_.mouthO > 0.25f) {
        int mr = (int)lroundf(2.0f + cur_.mouthO * 2.5f);
        g_.disc(mx, my, mr);
        g_.color(0);
        g_.disc(mx, my, std::max(1, mr - 1));
      } else {
        int hw = (int)lroundf(cur_.mouthW * 0.5f);
        int drop = (int)lroundf(cur_.mouthC * 4.0f);
        g_.line(mx - hw, my - drop / 2, mx, my + drop);
        g_.line(mx, my + drop, mx + hw, my - drop / 2);
      }
    }

    // Listening indicator in top-left corner (WakeNet 'Hi ESP' / BOOT mic window)
    if (listening_) {
      int pr = (sinf(tSec * 12.0f) > 0.0f) ? 3 : 2;
      g_.color(1);
      g_.disc(6, 6, pr);
    }
  }

private:
  struct EyeP {
    float w, h, r, lid, slope, cheek, yoff, heart;
  };
  struct Pose {
    EyeP eye[2];
    float mouthW, mouthC, mouthO;
  };

  uint32_t rng() {
    seed_ = seed_ * 1664525u + 1013904223u;
    return seed_;
  }

  void drawHeart(int cx, int cy, int r) {
    g_.color(1);
    int hr = std::max(3, r / 2 + 1);
    g_.disc(cx - hr + 1, cy - hr / 2, hr);
    g_.disc(cx + hr - 1, cy - hr / 2, hr);
    g_.tri(cx - hr * 2 + 1, cy - 1, cx + hr * 2 - 1, cy - 1, cx, cy + r + 2);
  }

  void applyTarget(Expr e, Pose &p) const {
    float dr = (float)defaultR_;
    EyeP base = {26.0f, 34.0f, std::max(dr, 10.0f), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    p.eye[0] = base;
    p.eye[1] = base;
    p.mouthW = 10.0f;
    p.mouthC = 0.25f;
    p.mouthO = 0.0f;

    switch (e) {
      case Expr::HAPPY:
        p.eye[0] = p.eye[1] = {28.0f, 30.0f, 12.0f, 0.0f, 0.0f, 0.62f, -2.0f, 0.0f};
        p.mouthW = 20.0f; p.mouthC = 1.0f;
        break;
      case Expr::SAD:
        p.eye[0] = p.eye[1] = {24.0f, 32.0f, 10.0f, 0.30f, -0.90f, 0.0f, 3.0f, 0.0f};
        p.mouthW = 14.0f; p.mouthC = -0.85f;
        break;
      case Expr::ANGRY:
        p.eye[0] = p.eye[1] = {30.0f, 28.0f, 5.0f, 0.34f, 1.0f, 0.0f, 1.0f, 0.0f};
        p.mouthW = 18.0f; p.mouthC = -0.45f;
        break;
      case Expr::SLEEPY:
        p.eye[0] = p.eye[1] = {28.0f, 15.0f, 7.0f, 0.28f, -0.20f, 0.0f, 4.0f, 0.0f};
        p.mouthW = 8.0f; p.mouthC = 0.0f; p.mouthO = 0.55f;
        break;
      case Expr::LOVE:
        p.eye[0] = p.eye[1] = {26.0f, 26.0f, 10.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
        p.mouthW = 18.0f; p.mouthC = 0.90f;
        break;
      case Expr::SURPRISED:
        p.eye[0] = p.eye[1] = {30.0f, 42.0f, 14.0f, 0.0f, 0.0f, 0.0f, -2.0f, 0.0f};
        p.mouthW = 10.0f; p.mouthO = 1.0f;
        break;
      case Expr::WINK:
        p.eye[0] = {28.0f, 32.0f, 11.0f, 0.0f, 0.0f, 0.50f, -1.0f, 0.0f};
        p.eye[1] = {28.0f, 4.0f,  2.0f,  0.0f, 0.0f, 0.0f,  0.0f, 0.0f};
        p.mouthW = 18.0f; p.mouthC = 0.90f;
        break;
      case Expr::THINK:
        p.eye[0] = {21.0f, 26.0f, 8.0f,  0.18f, 0.50f, 0.0f, 1.0f,  0.0f};
        p.eye[1] = {27.0f, 36.0f, 10.0f, 0.0f,  0.0f,  0.0f, -2.0f, 0.0f};
        p.mouthW = 9.0f; p.mouthC = -0.10f;
        break;
      case Expr::NEUTRAL:
      default:
        break;
    }
  }

  G &g_;
  int defaultR_;
  Expr expr_ = Expr::NEUTRAL;
  bool compact_ = false;
  bool listening_ = false;
  Pose cur_{};
  Pose tgt_{};

  float gazeX_ = 0.0f, gazeY_ = 0.0f;
  float gazeReqX_ = 0.0f, gazeReqY_ = 0.0f;
  float idleGX_ = 0.0f, idleGY_ = 0.0f;
  float blink_ = 0.0f, blinkTarget_ = 0.0f;
  float bounce_ = 0.0f;
  bool doubleBlink_ = false;

  uint32_t lastNow_ = 0u;
  uint32_t blinkStart_ = 0u;
  uint32_t nextBlink_ = 2600u;
  uint32_t nextSaccade_ = 1800u;
  uint32_t gazeReqUntil_ = 0u;
  uint32_t confusedUntil_ = 0u;
  uint32_t seed_ = 0x5A3C9E17u;
};
