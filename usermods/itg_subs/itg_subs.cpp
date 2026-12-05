#include "wled.h"
#include <math.h>
#include <vector>

#ifndef ITG_SUBS_CTRL_UDP_PORT
  #define ITG_SUBS_CTRL_UDP_PORT 21327
#endif

#ifdef WLED_QEMU_SIM
  #ifndef ITG_SUBS_UDP_PORT
    #define ITG_SUBS_UDP_PORT 21325
  #endif
#endif

struct BossCheckerRuntime {
  float         bpm       = 0.0f;   // 0 = use preset sx; else 30.0..300.0
  float         beats     = 4.0f;   // beats per checkerboard swap (default 4.0)
  float         phaseFrac = 0.0f;   // [0.0, 1.0) continuous progress within current swap
  unsigned long lastNow   = 0;      // last strip.now observed
  bool          stepOdd   = false;  // current checkerboard parity
};

static BossCheckerRuntime s_bossRt[2];  // 0 = left (Seg 0), 1 = right (Seg 1)
static uint8_t s_ringFillFxId      = 255;
static uint8_t s_bossCheckerFxId   = 255;
static uint8_t s_toastyBurstFxId   = 255;
static uint8_t s_crownPrestigeFxId = 255;

static const char _data_FX_MODE_ITG_RING_FILL[] PROGMEM =
  "ITG Ring Fill@Fill time,Softness,Top LED,,,Top to Bottom;Fill,Bg;!;01;sx=50,ix=80,c1=0,o1=0";

/*
 * One-shot symmetric circular fill starting at 0% dark on segment reset/load
 * and holding at 100% solid until the game_event expires.
 *   - Fill time (sx): duration in 20ms steps (sx=50 -> 1.0s, min 100ms, max 5.1s)
 *   - Softness  (ix): 0 = crisp LED-by-LED, 80 = smooth ~1-LED edge, 255 = wide fade
 *   - Top LED   (c1): LED index at 12 o'clock / noon (default 0)
 *   - Top to Bottom (o1): unchecked = bottom->top (thumbs_up), checked = top->bottom (thumbs_down)
 */
static void mode_itg_ring_fill() {
  const unsigned n = SEGLEN;
  if (n == 0) return;

  const uint16_t sig = (static_cast<uint16_t>(SEGMENT.check1 ? 1 : 0) << 12)
                     | (static_cast<uint16_t>(SEGMENT.custom1 & 0x0F) << 8)
                     | static_cast<uint16_t>(SEGMENT.speed);
  if (SEGENV.call == 0 || SEGENV.aux0 != sig) {
    SEGENV.step = millis();
    SEGENV.aux0 = sig;
  }

  unsigned long fillMs = static_cast<unsigned long>(SEGMENT.speed) * 20UL;
  if (fillMs < 100UL) fillMs = 100UL;

  const unsigned long elapsed = millis() - SEGENV.step;
  const float p = (elapsed >= fillMs) ? 1.0f : (static_cast<float>(elapsed) / static_cast<float>(fillMs));

  const float soft = (static_cast<float>(SEGMENT.intensity) / 255.0f) * 0.35f;
  const float wave = p * (1.0f + soft);

  const int topIdx = static_cast<int>(SEGMENT.custom1 % n);
  const float half = (n > 1) ? static_cast<float>(n / 2) : 1.0f;
  const bool topToBottom = SEGMENT.check1;
  const uint32_t bgCol = SEGCOLOR(1);

  for (unsigned i = 0; i < n; i++) {
    int d = (static_cast<int>(i) - topIdx + static_cast<int>(n)) % static_cast<int>(n);
    int distFromTop = (d <= static_cast<int>(n / 2)) ? d : (static_cast<int>(n) - d);
    float pos = topToBottom ? (static_cast<float>(distFromTop) / half)
                            : ((half - static_cast<float>(distFromTop)) / half);

    uint8_t blend;
    if (p >= 1.0f) {
      blend = 255;
    } else if (soft < 0.005f) {
      blend = (p > 0.0f && pos <= p) ? 255 : 0;
    } else {
      float f = (wave - pos) / soft;
      if (f <= 0.0f)      blend = 0;
      else if (f >= 1.0f) blend = 255;
      else                blend = static_cast<uint8_t>(f * 255.0f);
    }

    uint32_t fillCol = SEGMENT.color_from_palette(i, true, true, 0);
    SEGMENT.setPixelColor(i, color_blend(bgCol, fillCol, blend));
  }
}

static const char _data_FX_MODE_ITG_BOSS_CHECKER[] PROGMEM =
  "ITG Boss Checker@Swap time,Color cycle,Block size,Swap fade,,Alt L/R;Color A,Color B,Bg;;01;sx=30,ix=14,c1=1,c2=35,o1=0";

/*
 * Alternating checkerboard that swaps lit/dark cells every few seconds while
 * smoothly morphing the active color between Color A (col[0]) and Color B (col[1]).
 *   - Swap time   (sx): hold duration per phase in 100ms steps (sx=30 -> 3.0s, min 200ms)
 *   - Color cycle (ix): full A->B->A morph duration in 500ms steps (ix=32 -> 16.0s; 0 = static A)
 *   - Block size  (c1): LEDs per alternating cell (1 = 1-LED checkerboard, 2 = 2-LED, etc.)
 *   - Swap fade   (c2): crossfade time on swap in 10ms steps (0 = crisp snap, 35 = 350ms fade)
 *   - Alt L/R     (o1): checked = opposite checkerboard phase on Right segment
 */
static void mode_itg_boss_checker() {
  const unsigned n = SEGLEN;
  if (n == 0) return;

  const unsigned long now = strip.now;
  const uint8_t segId = strip.getCurrSegmentId();
  unsigned long swapMs = static_cast<unsigned long>(SEGMENT.speed) * 100UL;
  if (swapMs < 200UL) swapMs = 200UL;

  uint32_t activeCol = SEGCOLOR(0);
  if (SEGMENT.intensity > 0) {
    const unsigned long cycleMs = static_cast<unsigned long>(SEGMENT.intensity) * 500UL;
    const float phase = static_cast<float>(now % cycleMs) / static_cast<float>(cycleMs);
    const float t = 0.5f - 0.5f * cosf(phase * 6.2831853f);
    activeCol = color_blend(SEGCOLOR(0), SEGCOLOR(1), static_cast<uint8_t>(t * 255.0f + 0.5f));
  }
  const uint32_t bgCol = SEGCOLOR(2);

  unsigned block = SEGMENT.custom1;
  if (block < 1) block = 1;
  if (n > 1 && block > n / 2) block = n / 2;

  bool phaseOdd = false;
  unsigned long inStepMs = 0;

  if (segId < 2 && s_bossRt[segId].bpm > 0.0f) {
    BossCheckerRuntime& rt = s_bossRt[segId];
    float swapMsF = (60000.0f * rt.beats) / rt.bpm;
    if (swapMsF < 100.0f) swapMsF = 100.0f;
    swapMs = static_cast<unsigned long>(swapMsF + 0.5f);

    if (SEGENV.call == 0) {
      rt.phaseFrac = 0.0f;
      rt.stepOdd   = false;
      rt.lastNow   = now;
    } else {
      const unsigned long deltaMs = now - rt.lastNow;
      rt.lastNow = now;
      if (deltaMs > 0UL && deltaMs < 10000UL) {
        rt.phaseFrac += static_cast<float>(deltaMs) / swapMsF;
        if (rt.phaseFrac >= 1.0f) {
          const unsigned long wraps = static_cast<unsigned long>(rt.phaseFrac);
          if (wraps & 1UL) rt.stepOdd = !rt.stepOdd;
          rt.phaseFrac -= static_cast<float>(wraps);
        }
      }
    }
    phaseOdd = rt.stepOdd;
    inStepMs = static_cast<unsigned long>(rt.phaseFrac * swapMsF);
  } else {
    const unsigned long stepIdx = now / swapMs;
    inStepMs = now % swapMs;
    phaseOdd = (stepIdx & 1UL) != 0;
  }

  if (SEGMENT.check1 && (segId & 1U)) {
    phaseOdd = !phaseOdd;
  }

  unsigned long fadeMs = static_cast<unsigned long>(SEGMENT.custom2) * 10UL;
  if (fadeMs > swapMs / 2UL) fadeMs = swapMs / 2UL;

  uint8_t blendOn  = 255;
  uint8_t blendOff = 0;
  if (fadeMs > 0 && inStepMs < fadeMs) {
    blendOn  = static_cast<uint8_t>((inStepMs * 255UL) / fadeMs);
    blendOff = static_cast<uint8_t>(255U - blendOn);
  }

  for (unsigned i = 0; i < n; i++) {
    const bool cellOdd = ((i / block) & 1U) != 0;
    const bool isLit = (cellOdd == phaseOdd);
    SEGMENT.setPixelColor(i, color_blend(bgCol, activeCol, isLit ? blendOn : blendOff));
  }
}

static const char _data_FX_MODE_ITG_TOASTY_BURST[] PROGMEM =
  "ITG Toasty Burst@Spark speed,Spark density,Flash decay,,;Amber,Flash,Ember;!;01;sx=170,ix=185,c1=90";

/*
 * Mid-song 250-combo "Toasty!" celebration tailored for a 12-IC circular subwoofer ring:
 *   - Instant frame-0 white-gold impact flash decaying quadratically into warm pulsing amber/ember.
 *   - Crackling golden/white-hot firework embers with circular neighbor bloom around the ring.
 *   - Secondary mid-burst 3-point firework pop around ~850ms to punctuate the 2s duration.
 *   - Spark speed   (sx): ember decay & shimmer tempo (higher = snappier crackle)
 *   - Spark density (ix): firework ignition probability per frame
 *   - Flash decay   (c1): initial white-gold impact duration in 4ms steps (c1=90 -> 360ms, min 120ms)
 */
static void mode_itg_toasty_burst() {
  const unsigned n = SEGLEN;
  if (n == 0) return;

  constexpr unsigned MAX_SPARK_LEDS = 32;
  struct ToastyState {
    unsigned long startMs;
    unsigned long lastMs;
    uint8_t       secondPopDone;
    uint8_t       heat[MAX_SPARK_LEDS];
    uint8_t       whiteHot[MAX_SPARK_LEDS];
  };

  if (!SEGENV.allocateData(sizeof(ToastyState))) {
    SEGMENT.fill(SEGCOLOR(0));
    return;
  }
  ToastyState* st = reinterpret_cast<ToastyState*>(SEGENV.data);
  const unsigned long now = millis();
  const unsigned count = (n < MAX_SPARK_LEDS) ? n : MAX_SPARK_LEDS;

  if (SEGENV.call == 0 || st->startMs == 0) {
    st->startMs       = now;
    st->lastMs        = now;
    st->secondPopDone = 0;
    for (unsigned i = 0; i < count; i++) {
      // Seed immediate crackling hot embers right behind the frame-0 flash
      st->heat[i]     = hw_random8(110, 240);
      st->whiteHot[i] = (hw_random8() < 110) ? 1 : 0;
    }
  }

  unsigned long dt = now - st->lastMs;
  if (dt > 200UL) dt = 200UL;
  st->lastMs = now;
  const unsigned long elapsed = now - st->startMs;

  // Frame-rate independent ember decay (higher sx = snappier crackle)
  const float decayPerSec = 260.0f + static_cast<float>(SEGMENT.speed) * 2.2f;
  const uint8_t decayStep = static_cast<uint8_t>(min(255.0f, (decayPerSec * static_cast<float>(dt)) / 1000.0f));
  for (unsigned i = 0; i < count; i++) {
    st->heat[i] = (st->heat[i] > decayStep) ? static_cast<uint8_t>(st->heat[i] - decayStep) : 0;
  }

  // Secondary punchy 3-point firework pop ~850ms into the 2s Toasty
  if (!st->secondPopDone && elapsed >= 850UL) {
    st->secondPopDone = 1;
    const unsigned offset = hw_random8(static_cast<uint8_t>(count));
    const unsigned stride = (count >= 3) ? (count / 3) : 1;
    for (unsigned k = 0; k < 3; k++) {
      const unsigned idx = (offset + k * stride) % count;
      st->heat[idx]     = 255;
      st->whiteHot[idx] = 1;
      const unsigned prev = (idx + count - 1) % count;
      const unsigned next = (idx + 1) % count;
      if (st->heat[prev] < 185) st->heat[prev] = 185;
      if (st->heat[next] < 185) st->heat[next] = 185;
    }
  }

  // Continuous crackling golden/white-hot firework ignitions
  const uint8_t density = SEGMENT.intensity;
  const unsigned attempts = 1U + (density / 96U);
  for (unsigned a = 0; a < attempts; a++) {
    if (hw_random8() < density) {
      const unsigned idx = hw_random8(static_cast<uint8_t>(count));
      const uint8_t peak = hw_random8(180, 255);
      if (peak > st->heat[idx]) st->heat[idx] = peak;
      st->whiteHot[idx] = (hw_random8() < 120) ? 1 : 0;
      const uint8_t bloom = static_cast<uint8_t>(peak >> 1);
      const unsigned prev = (idx + count - 1) % count;
      const unsigned next = (idx + 1) % count;
      if (bloom > st->heat[prev]) st->heat[prev] = bloom;
      if (bloom > st->heat[next]) st->heat[next] = bloom;
    }
  }

  // Initial full-ring white-gold impact flash (quadratic decay)
  unsigned long flashMs = static_cast<unsigned long>(SEGMENT.custom1) * 4UL;
  if (flashMs < 120UL) flashMs = 120UL;
  uint8_t flashBlend = 0;
  if (elapsed < flashMs) {
    const float rem = 1.0f - (static_cast<float>(elapsed) / static_cast<float>(flashMs));
    flashBlend = static_cast<uint8_t>(rem * rem * 255.0f + 0.5f);
  }

  const uint32_t amberCol = SEGCOLOR(0);
  const uint32_t flashCol = SEGCOLOR(1) ? SEGCOLOR(1) : RGBW32(255, 230, 120, 255);
  const uint32_t emberCol = SEGCOLOR(2);

  // Subtle lively circular golden shimmer underneath the sparks
  const float shimmerPhase = static_cast<float>(elapsed) * (0.004f + static_cast<float>(SEGMENT.speed) * 0.00003f);

  for (unsigned i = 0; i < n; i++) {
    const unsigned idx = i % count;
    const float angle = (static_cast<float>(i) * 6.2831853f) / static_cast<float>(n);
    const float wave = 0.5f + 0.5f * sinf(angle * 2.0f - shimmerPhase);
    const uint8_t baseMix = static_cast<uint8_t>(70.0f + wave * 115.0f);
    uint32_t col = color_blend(emberCol, amberCol, baseMix);

    const uint8_t h = st->heat[idx];
    if (h > 0) {
      if (h < 145) {
        const uint8_t b = static_cast<uint8_t>((static_cast<uint16_t>(h) * 255U) / 145U);
        col = color_blend(col, amberCol, b);
      } else {
        const uint8_t b = static_cast<uint8_t>((static_cast<uint16_t>(h - 145) * 255U) / 110U);
        const uint32_t peakCol = st->whiteHot[idx] ? flashCol : color_blend(amberCol, flashCol, 150);
        col = color_blend(amberCol, peakCol, b);
      }
    }

    if (flashBlend > 0) {
      col = color_blend(col, flashCol, flashBlend);
    }

    SEGMENT.setPixelColor(i, col);
  }
}

static const char _data_FX_MODE_ITG_CROWN_PRESTIGE[] PROGMEM =
  "ITG Crown Prestige@Orbit speed,Burst rate,Rainbow mix,Top LED,,Intro sweep;Gold,Diamond,Bg;!;01;sx=145,ix=165,c1=190,c2=0,o1=1";

/*
 * Grand #1 Machine Record celebration tailored for a 12-IC circular subwoofer ring:
 *   - Phase 1 (0..480ms, if o1 checked): symmetrical bottom->top golden fanfare sweep
 *     converging at the 12 o'clock crown in a brilliant diamond white-gold starburst.
 *   - Phase 2 (ongoing): shimmering rich-gold dual orbiting crown chase with a 12 o'clock
 *     halo shimmer, punctuated by expanding circular prismatic rainbow & diamond-white fireworks.
 *   - Orbit speed (sx): golden crown orbit velocity
 *   - Burst rate  (ix): firework spawn rate
 *   - Rainbow mix (c1): 0 = pure gold/diamond prestige, 255 = vivid prismatic rainbow fireworks
 *   - Top LED     (c2): LED index at 12 o'clock / noon crown (default 0)
 *   - Intro sweep (o1): checked = open with bottom->top crown fanfare sweep
 */
static void mode_itg_crown_prestige() {
  const unsigned n = SEGLEN;
  if (n == 0) return;

  constexpr unsigned MAX_BURSTS = 3;
  struct CrownBurst {
    uint8_t       active;
    uint8_t       center;
    uint8_t       hue;
    uint8_t       isDiamond;
    unsigned long startMs;
  };
  struct CrownState {
    unsigned long startMs;
    unsigned long lastBurstMs;
    uint16_t      burstCount;
    CrownBurst    bursts[MAX_BURSTS];
  };

  if (!SEGENV.allocateData(sizeof(CrownState))) {
    SEGMENT.fill(SEGCOLOR(0));
    return;
  }
  CrownState* st = reinterpret_cast<CrownState*>(SEGENV.data);
  const unsigned long now = millis();

  if (SEGENV.call == 0 || st->startMs == 0) {
    st->startMs     = now;
    st->lastBurstMs = now;
    st->burstCount  = 0;
    for (unsigned b = 0; b < MAX_BURSTS; b++) {
      st->bursts[b].active = 0;
    }
  }

  const unsigned long elapsed = now - st->startMs;
  const int topIdx = static_cast<int>(SEGMENT.custom2 % n);
  const float half = (n > 1) ? static_cast<float>(n / 2) : 1.0f;

  const uint32_t goldCol    = SEGCOLOR(0);
  const uint32_t diamondCol = SEGCOLOR(1) ? SEGCOLOR(1) : RGBW32(255, 240, 190, 255);
  const uint32_t bgCol      = SEGCOLOR(2);
  const uint8_t  rainbowMix = SEGMENT.custom1;

  // Phase 1: Symmetrical bottom->top golden fanfare sweep meeting at 12 o'clock crown
  constexpr unsigned long SWEEP_MS = 480UL;
  constexpr unsigned long FLASH_MS = 220UL;
  if (SEGMENT.check1 && elapsed < SWEEP_MS) {
    const float p = static_cast<float>(elapsed) / static_cast<float>(SWEEP_MS);
    for (unsigned i = 0; i < n; i++) {
      int d = (static_cast<int>(i) - topIdx + static_cast<int>(n)) % static_cast<int>(n);
      int distFromTop = (d <= static_cast<int>(n / 2)) ? d : (static_cast<int>(n) - d);
      float pos = (half - static_cast<float>(distFromTop)) / half;  // 0 = bottom, 1 = top crown

      float diff = p - pos;
      uint32_t col = bgCol;
      if (diff >= -0.18f) {
        if (fabsf(diff) < 0.22f) {
          float crest = 1.0f - (fabsf(diff) / 0.22f);
          col = color_blend(goldCol, diamondCol, static_cast<uint8_t>(crest * 255.0f));
        } else if (diff > 0.0f) {
          uint8_t trail = static_cast<uint8_t>(max(90.0f, 235.0f - diff * 140.0f));
          col = color_blend(bgCol, goldCol, trail);
        } else {
          uint8_t lead = static_cast<uint8_t>(((diff + 0.18f) / 0.18f) * 180.0f);
          col = color_blend(bgCol, goldCol, lead);
        }
      }
      SEGMENT.setPixelColor(i, col);
    }
    return;
  }

  // Spawn circular rainbow & diamond firework bursts after intro sweep completes
  constexpr unsigned long BURST_DUR_MS = 620UL;
  const unsigned long minIntervalMs = 220UL + (static_cast<unsigned long>(255U - SEGMENT.intensity) * 3UL);
  const unsigned long postSweepMs   = SEGMENT.check1 ? (elapsed > SWEEP_MS ? elapsed - SWEEP_MS : 0UL) : elapsed;

  if (postSweepMs >= 160UL && (now - st->lastBurstMs) >= minIntervalMs) {
    for (unsigned b = 0; b < MAX_BURSTS; b++) {
      if (!st->bursts[b].active) {
        st->bursts[b].active    = 1;
        st->bursts[b].startMs   = now;
        st->bursts[b].isDiamond = ((st->burstCount % 3U) == 2U) ? 1 : 0;
        if (st->bursts[b].isDiamond) {
          int jitter = static_cast<int>(hw_random8(5)) - 2;
          st->bursts[b].center = static_cast<uint8_t>((topIdx + jitter + static_cast<int>(n)) % static_cast<int>(n));
        } else {
          st->bursts[b].center = hw_random8(static_cast<uint8_t>(n));
        }
        st->bursts[b].hue = static_cast<uint8_t>((st->burstCount * 97U + hw_random8(24)) & 0xFFU);
        st->burstCount++;
        st->lastBurstMs = now;
        break;
      }
    }
  }

  // Expire finished bursts
  for (unsigned b = 0; b < MAX_BURSTS; b++) {
    if (st->bursts[b].active && (now - st->bursts[b].startMs) >= BURST_DUR_MS) {
      st->bursts[b].active = 0;
    }
  }

  // Crown convergence starburst overlay immediately following the intro sweep
  float crownFlash = 0.0f;
  if (SEGMENT.check1 && elapsed >= SWEEP_MS && elapsed < (SWEEP_MS + FLASH_MS)) {
    float rem = 1.0f - static_cast<float>(elapsed - SWEEP_MS) / static_cast<float>(FLASH_MS);
    crownFlash = rem * rem;
  }

  // Dual orbiting golden crests + subtle 12 o'clock crown halo
  const float orbitSpeed = 0.0014f + static_cast<float>(SEGMENT.speed) * 0.000018f;
  const float orbitPhase = static_cast<float>(elapsed) * orbitSpeed;
  const float crownPulse = 0.5f + 0.5f * sinf(static_cast<float>(elapsed) * 0.0065f);

  for (unsigned i = 0; i < n; i++) {
    const float angle = (static_cast<float>(i) * 6.2831853f) / static_cast<float>(n);
    const float wave = 0.5f + 0.5f * cosf(angle * 2.0f - orbitPhase);
    const float shaped = wave * wave;
    uint8_t goldMix = static_cast<uint8_t>(85.0f + shaped * 170.0f);
    uint32_t col = color_blend(bgCol, goldCol, goldMix);

    // Subtle 12 o'clock crown shimmer (topIdx & ±1)
    int dTop = (static_cast<int>(i) - topIdx + static_cast<int>(n)) % static_cast<int>(n);
    int distTop = (dTop <= static_cast<int>(n / 2)) ? dTop : (static_cast<int>(n) - dTop);
    if (distTop <= 1) {
      float halo = (distTop == 0 ? 1.0f : 0.45f) * (0.28f + 0.35f * crownPulse);
      col = color_blend(col, diamondCol, static_cast<uint8_t>(halo * 255.0f));
    }

    // Intro crown starburst bloom radiating outward from 12 o'clock
    if (crownFlash > 0.01f && distTop <= 3) {
      float falloff = 1.0f - (static_cast<float>(distTop) / 4.0f);
      uint8_t fb = static_cast<uint8_t>(crownFlash * falloff * 255.0f);
      col = color_blend(col, diamondCol, fb);
    }

    // Overlay active circular rainbow / diamond firework bursts
    for (unsigned b = 0; b < MAX_BURSTS; b++) {
      if (!st->bursts[b].active) continue;
      const float age = static_cast<float>(now - st->bursts[b].startMs) / static_cast<float>(BURST_DUR_MS);
      const float radius = age * 2.6f;
      int dc = (static_cast<int>(i) - static_cast<int>(st->bursts[b].center) + static_cast<int>(n)) % static_cast<int>(n);
      int dist = (dc <= static_cast<int>(n / 2)) ? dc : (static_cast<int>(n) - dc);

      float ringDist = fabsf(static_cast<float>(dist) - radius);
      if (ringDist < 1.15f) {
        float env = (1.0f - age) * (1.0f - (ringDist / 1.15f));
        if (env > 0.01f) {
          uint32_t burstCol;
          if (st->bursts[b].isDiamond || age < 0.16f) {
            burstCol = diamondCol;
          } else {
            CRGB rgb;
            hsv2rgb_spectrum(CHSV(static_cast<uint8_t>(st->bursts[b].hue + dist * 22U), 245, 255), rgb);
            uint32_t rainbowCol = RGBW32(rgb.r, rgb.g, rgb.b, 0);
            burstCol = color_blend(diamondCol, rainbowCol, rainbowMix);
          }
          uint8_t blendAmt = static_cast<uint8_t>(min(255.0f, env * 320.0f));
          col = color_blend(col, burstCol, blendAmt);
        }
      }
    }

    SEGMENT.setPixelColor(i, col);
  }
}

/*
 * ITG Dedicab Sub-Lights Usermod (itg_subs)
 *
 * Manages two independent subwoofer LED strips:
 *   - "left"  -> Segment 0 (P1 / Left Sub)
 *   - "right" -> Segment 1 (P2 / Right Sub)
 *
 * Each side has two orthogonal base state variables (RAM-only, zero flash wear):
 *   1. preset     - Active base preset (by case-insensitive name or numeric ID;
 *                   boot default: defaultPreset = "stock_itg")
 *   2. io_toggle  - Whether hardware IO33 (BrokeIO 12V via PC817) gates this side
 *                   on/off in real time (boot default: true)
 *
 * Plus an optional timed "game_event" overlay (requires sec > 0):
 *   - Ignores IO33 while running.
 *   - On expiry, returns to that side's prior base state, OR updates the base
 *     state to optional "next_preset" and/or "next_io_toggle".
 *
 * Presets are remapped onto the target segment while stripping global bri/on
 * (preserving master brightness & avoiding GPIO 12 mechanical relay clicking)
 * and stripping segment bounds/orientation/offset (preserving CCW/CW symmetry).
 *
 * JSON API examples (POST http://<wled-ip>/json/state):
 *   Both sides screen state:
 *     {"itg_subs":{"preset":"music_select","io_toggle":false}}
 *   Both sides with Simply Love theme color (single RGB/hex or 1-3 colors):
 *     {"itg_subs":{"preset":"music_select","io_toggle":false,"col":[255,59,139]}}
 *     {"itg_subs":{"preset":"music_select","io_toggle":false,"col":[[255,59,139],[140,30,220],[40,0,60]]}}
 *   Live color-only crossfade (updates base color without resetting animation):
 *     {"itg_subs":{"col":"#00D4FF","tt":300}}
 *   Smooth master brightness (0-255, RAM-only, no animation reset):
 *     {"itg_subs":{"bri":128}}  or  {"bri":128,"itg_subs":{"preset":"stock_itg","io_toggle":true,"col":[40,230,120]}}
 *   Both sides back to normal gameplay (omitting col restores saved preset colors):
 *     {"itg_subs":{"preset":"stock_itg","io_toggle":true}}
 *   P1 timed FEC (returns to P1's prior base preset + color; P2 untouched):
 *     {"itg_subs":{"left":{"game_event":"FEC","sec":6}}}
 *   P1 mid-song Toasty (default 2s, tt_in 150ms, tt_out 450ms if omitted):
 *     {"itg_subs":{"left":{"game_event":"toasty","sec":2,"next_preset":"stock_itg","next_io_toggle":true,"next_col":"#FF0093","tt_in":150,"tt_out":400}}}
 *   Stage-end PB / Machine Record celebrations (default 6s / 8s, tt_in 200ms, tt_out 1000ms):
 *     {"itg_subs":{"left":{"game_event":"personal_best","next_preset":"eval","next_io_toggle":false}}}
 *     {"itg_subs":{"game_event":"machine_record","next_preset":"eval","next_io_toggle":false}}
 *   Simultaneous P1 FC + P2 FFC:
 *     {"itg_subs":{"left":{"game_event":"FC","sec":6},"right":{"game_event":"FFC","sec":6}}}
 *   Song start event landing in themed stock_itg + io_toggle:
 *     {"itg_subs":{"game_event":"song_start","sec":4,"bpm":180,"next_preset":"stock_itg","next_io_toggle":true,"next_col":[40,230,120]}}
 *   Song start into BPM-synced boss_song (swaps every 4 beats by default, or custom "next_beats"):
 *     {"itg_subs":{"game_event":"song_start","sec":4,"bpm":180,"next_preset":"boss_song","next_io_toggle":true,"next_bpm":180}}
 *   Live BPM / beats adjustment without resetting animation (0 or null clears back to preset speed):
 *     {"itg_subs":{"bpm":160,"beats":2}}  or  {"itg_subs":{"bpm":0}}
 *   Live zero-flash-write IO33 simulation:
 *     {"itg_subs":{"sim":true,"bass":true}}
 */

class ITGSubsUsermod : public Usermod {
  private:
    static constexpr uint8_t NUM_SIDES = 2;  // 0 = left (Seg 0), 1 = right (Seg 1)
    static constexpr size_t  NAME_LEN  = 33;

    struct PresetEntry {
      uint8_t id;
      char    name[NAME_LEN];
    };

    struct ColorOverride {
      uint8_t  count     = 0;          // 0 = none (use preset default), 1..3 = slots supplied
      uint32_t colors[3] = {0, 0, 0};  // RGBW32(r, g, b, w)

      void clear() {
        count = 0;
        colors[0] = colors[1] = colors[2] = 0;
      }

      bool operator==(const ColorOverride& o) const {
        if (count != o.count) return false;
        for (uint8_t i = 0; i < count; i++) {
          if (colors[i] != o.colors[i]) return false;
        }
        return true;
      }

      bool operator!=(const ColorOverride& o) const {
        return !(*this == o);
      }
    };

    struct BpmOverride {
      float bpm   = 0.0f;  // 0 = none (use preset saved sx); else clamped 30.0..300.0
      float beats = 0.0f;  // 0 = effect default; else clamped 0.25..32.0

      bool active() const { return bpm > 0.0f; }

      void clear() {
        bpm   = 0.0f;
        beats = 0.0f;
      }

      bool operator==(const BpmOverride& o) const {
        return fabsf(bpm - o.bpm) < 0.01f && fabsf(beats - o.beats) < 0.001f;
      }

      bool operator!=(const BpmOverride& o) const {
        return !(*this == o);
      }
    };

    struct ColorCalParams {
      uint8_t r            = 255;
      uint8_t g            = 255;
      uint8_t b            = 255;
      bool    norm         = true;
      float   targetGamma  = 2.0f;
      bool    wledGammaOn  = false;
      float   wledGammaVal = 2.8f;

      bool operator==(const ColorCalParams& o) const {
        return r == o.r && g == o.g && b == o.b && norm == o.norm &&
               wledGammaOn == o.wledGammaOn &&
               fabsf(targetGamma - o.targetGamma) < 0.005f &&
               fabsf(wledGammaVal - o.wledGammaVal) < 0.005f;
      }

      bool operator!=(const ColorCalParams& o) const {
        return !(*this == o);
      }
    };

    struct SideState {
      // Base state (RAM)
      char          basePreset[NAME_LEN]     = "stock_itg";
      bool          baseIoToggle             = true;
      ColorOverride baseColor;
      BpmOverride   baseBpm;

      // Active timed game_event (RAM)
      bool          eventActive     = false;
      char          eventPreset[NAME_LEN] = "";
      ColorOverride eventColor;
      BpmOverride   eventBpm;
      unsigned long eventStartMs    = 0;
      uint32_t      eventDurationMs = 0;
      bool          hasNextPreset   = false;
      char          nextPreset[NAME_LEN] = "";
      ColorOverride nextColor;
      BpmOverride   nextBpm;
      bool          hasNextIoToggle = false;
      bool          nextIoToggle    = true;
      uint16_t      eventOutroMs    = 0;
      bool          bootPendingTimer = false;

      // Pending preset load queue (independent per side)
      bool          pendingApply         = false;
      char          pendingPreset[NAME_LEN] = "";
      ColorOverride pendingColor;
      BpmOverride   pendingBpm;
      uint16_t      pendingTransitionMs  = 0;
      bool          pendingAllowMultiSeg = false;
      bool          pendingForceReset    = false;

      // Currently applied preset metadata & overrides on this side (0 = unknown / externally modified)
      uint8_t        appliedPresetId        = 0;
      uint8_t        appliedPresetPal       = 0;
      uint8_t        appliedPresetFx        = 0;
      uint8_t        appliedPresetSpeed     = DEFAULT_SPEED;
      uint8_t        appliedPresetIntensity = DEFAULT_INTENSITY;
      bool           appliedPresetCheck1    = false;
      ColorOverride  appliedColor;
      ColorCalParams appliedCal;
      BpmOverride    appliedBpm;

#ifdef WLED_QEMU_SIM
      // Effective gameplay BPM tracked for QEMU automatic IO33 simulation
      // (captures song_start's bpm even when next_preset is stock_itg without next_bpm)
      float         qemuGameplayBpm        = 0.0f;
      float         nextQemuGameplayBpm    = 0.0f;
#endif
    };

#ifdef WLED_QEMU_SIM
    static constexpr uint8_t DEFAULT_CAL_R = 255;
    static constexpr uint8_t DEFAULT_CAL_G = 255;
    static constexpr uint8_t DEFAULT_CAL_B = 255;
#else
    static constexpr uint8_t DEFAULT_CAL_R = 255;
    static constexpr uint8_t DEFAULT_CAL_G = 145;
    static constexpr uint8_t DEFAULT_CAL_B = 200;
#endif

    // Persistent config (saved in cfg.json via Config -> Usermods -> ITGSubs)
    bool     enabled       = true;
    int8_t   ioPin         = 33;            // GL-C-016WL-D extended header IO33
    bool     activeLow     = true;          // PC817 pulls OUT -> GND (LOW) when 12V is ON
    uint16_t debounceMs    = 5;             // Short EMI glitch filter
    String   defaultPreset  = "stock_itg";   // Boot default preset name or ID
    String   bootAnimPreset = "song_start";  // Boot power-on animation preset (blank = off)
    float    bootAnimSec    = 3.0f;          // Boot animation duration in seconds (0 = off)
    uint8_t  offScale       = 0;             // 0 = blackout when IO is OFF; 1..254 = dim glow
    uint8_t  calR          = DEFAULT_CAL_R; // API col Red balance (0..255)
    uint8_t  calG          = DEFAULT_CAL_G; // API col Green balance (0..255)
    uint8_t  calB          = DEFAULT_CAL_B; // API col Blue balance (0..255)
    bool     colNorm       = true;          // Peak-normalize primary RGB API col to 255
    float    colGamma      = 2.0f;          // Target effective color gamma (0 = off, else 0.5..3.0)

    // Runtime state (100% RAM, zero flash writes; sim flags always reset to false on boot)
    int8_t        allocatedPin                 = -1;
    bool          initDone                     = false;
    bool          rawHwState                   = false;
    bool          hwIoActive                   = false;
    unsigned long lastRawChangeMs              = 0;
    bool          simIO                        = false;
    bool          simBass                      = false;
    uint16_t      simBpm                       = 0;      // 0 = manual on/off; 30..300 = BPM oscillation
    unsigned long lastSimToggleMs              = 0;
    WiFiUDP       ctrlUdp;
    bool          ctrlUdpStarted               = false;
    uint32_t      lastCtrlUdpGen               = 0;
    uint32_t      lastCtrlUdpSeq               = 0;
    uint32_t      ctrlUdpPackets               = 0;
#ifdef WLED_QEMU_SIM
    bool          autoSimBpm                   = false;  // true when QEMU auto-BPM oscillator is armed/active
    bool          manualSimBpmMode             = false;  // true when user explicitly enabled sim_bpm > 0
    WiFiUDP       bassUdp;
    bool          udpStarted                   = false;
#endif
    bool          applyingInternal             = false;
    bool          preserveAppliedOnStateChange = false;
    bool          effectRegistered             = false;
    uint8_t       bootLoopTicks                = 0;
    unsigned long setupDoneMs                  = 0;

    SideState sides[NUM_SIDES];

    // In-RAM preset name -> ID + raw /presets.json cache (refreshed only when presetsModifiedTime changes)
    static constexpr size_t MAX_PRESETS_RAM_CACHE = 16384;
    std::vector<PresetEntry> presetCache;
    String        presetsFileCache;
    bool          cacheLoaded          = false;
    unsigned long cachedPresetsModTime = 0;
    unsigned long lastCacheRetryMs     = 0;

    static const char _name[];
    static const char _jsonKey[];
    static const char _enabled[];

    static uint8_t clampByte(int v) {
      if (v < 0) return 0;
      if (v > 255) return 255;
      return static_cast<uint8_t>(v);
    }

    static bool parseSingleColor(JsonVariantConst val, uint32_t& out) {
      if (val.isNull()) return false;
      if (val.is<const char*>()) {
        const char* s = val.as<const char*>();
        if (!s || !s[0]) return false;
        if (s[0] == '#') s++;
        byte rgbw[4] = {0, 0, 0, 0};
        if (!colorFromHexString(rgbw, s)) return false;
        out = RGBW32(rgbw[0], rgbw[1], rgbw[2], rgbw[3]);
        return true;
      }
      if (val.is<JsonArrayConst>()) {
        JsonArrayConst arr = val.as<JsonArrayConst>();
        if (arr.size() < 3) return false;
        // Guard against nested arrays like [[r,g,b], ...]
        if (arr[0].is<JsonArrayConst>() || arr[0].is<const char*>()) return false;
        uint8_t r = clampByte(arr[0].as<int>());
        uint8_t g = clampByte(arr[1].as<int>());
        uint8_t b = clampByte(arr[2].as<int>());
        uint8_t w = (arr.size() >= 4) ? clampByte(arr[3].as<int>()) : 0;
        out = RGBW32(r, g, b, w);
        return true;
      }
      return false;
    }

    static void parseColorOverride(JsonVariantConst val, ColorOverride& out) {
      out.clear();
      if (val.isNull()) return;

      // Single color: "#RRGGBB" or [r, g, b(, w)]
      uint32_t single = 0;
      if (parseSingleColor(val, single)) {
        out.colors[0] = single;
        out.count = 1;
        return;
      }

      // Array of 1..3 colors: [[r,g,b], ...] or ["#RRGGBB", ...]
      if (val.is<JsonArrayConst>()) {
        JsonArrayConst arr = val.as<JsonArrayConst>();
        for (size_t i = 0; i < arr.size() && out.count < 3; i++) {
          uint32_t c = 0;
          if (parseSingleColor(arr[i], c)) {
            out.colors[out.count++] = c;
          }
        }
      }
    }

    ColorCalParams currentColorCal() const {
      ColorCalParams c;
      c.r            = calR;
      c.g            = calG;
      c.b            = calB;
      c.norm         = colNorm;
      c.targetGamma  = colGamma;
      c.wledGammaOn  = gammaCorrectCol;
      c.wledGammaVal = gammaCorrectVal;
      return c;
    }

    static uint32_t normalizePrimaryRgb(uint32_t c) {
      const uint8_t r = R(c);
      const uint8_t g = G(c);
      const uint8_t b = B(c);
      const uint8_t w = W(c);
      if (w > 0) return c;  // Leave explicit RGBW / pure-white colors untouched
      const uint8_t m = max(r, max(g, b));
      if (m == 0 || m == 255) return c;
      const uint8_t nr = static_cast<uint8_t>((static_cast<uint16_t>(r) * 255U + (m >> 1)) / m);
      const uint8_t ng = static_cast<uint8_t>((static_cast<uint16_t>(g) * 255U + (m >> 1)) / m);
      const uint8_t nb = static_cast<uint8_t>((static_cast<uint16_t>(b) * 255U + (m >> 1)) / m);
      return RGBW32(nr, ng, nb, 0);
    }

    static uint8_t calibrateChannel(uint8_t ch, uint8_t gain, bool applyGammaLift, float gammaExp) {
      if (ch == 0 || gain == 0) return 0;
      uint8_t lifted = ch;
      if (applyGammaLift && ch < 255) {
        const float f = powf(static_cast<float>(ch) / 255.0f, gammaExp) * 255.0f;
        lifted = clampByte(static_cast<int>(lroundf(f)));
      }
      return static_cast<uint8_t>((static_cast<uint16_t>(lifted) * static_cast<uint16_t>(gain) + 127U) / 255U);
    }

    static uint32_t calibrateOverrideColor(uint32_t c, const ColorCalParams& cal) {
      const uint8_t r = R(c);
      const uint8_t g = G(c);
      const uint8_t b = B(c);
      const uint8_t w = W(c);
      if (r == 0 && g == 0 && b == 0) return c;  // Pure black or pure white-channel

      const bool applyGammaLift = cal.wledGammaOn && cal.targetGamma > 0.1f &&
                                  cal.wledGammaVal > 0.1f &&
                                  fabsf(cal.targetGamma - cal.wledGammaVal) >= 0.01f;
      const float gammaExp = applyGammaLift ? (cal.targetGamma / cal.wledGammaVal) : 1.0f;

      const uint8_t cr = calibrateChannel(r, cal.r, applyGammaLift, gammaExp);
      const uint8_t cg = calibrateChannel(g, cal.g, applyGammaLift, gammaExp);
      const uint8_t cb = calibrateChannel(b, cal.b, applyGammaLift, gammaExp);
      return RGBW32(cr, cg, cb, w);
    }

    // Derive a deep dark shadow shade (~10% brightness, same hue) from a primary color so
    // single-RGB palette presets (like music_select & eval) wrap symmetrically via pal=4.
    static uint32_t deriveDarkShadow(uint32_t primary) {
      const uint8_t r = R(primary);
      const uint8_t g = G(primary);
      const uint8_t b = B(primary);
      const uint8_t w = W(primary);

      // Pure white-channel color (no RGB)
      if (r == 0 && g == 0 && b == 0 && w > 0) {
        uint8_t dw = static_cast<uint8_t>((static_cast<uint16_t>(w) * 26U) / 255U);
        if (dw < 4) dw = 4;
        return RGBW32(0, 0, 0, dw);
      }

      CHSV hsv = rgb2hsv(CRGB(r, g, b));

      // Neutral / near-white RGB: pure deep dim shade
      if (hsv.s < 20) {
        return fast_color_scale(RGBW32(r, g, b, 0), 26);
      }

      // Deep shadow shade (same hue so purple never shifts to blue, rich saturation, ~10% value)
      uint16_t s2 = static_cast<uint16_t>(hsv.s) + 25U;
      if (s2 > 255U) s2 = 255U;
      uint8_t v2 = static_cast<uint8_t>((static_cast<uint16_t>(hsv.v) * 26U) / 255U);
      if (v2 < 8 && hsv.v > 0) v2 = 8;
      CHSV h2(hsv.h, static_cast<uint8_t>(s2), v2);
      CRGB rgb2;
      hsv2rgb_spectrum(h2, rgb2);
      return RGBW32(rgb2.r, rgb2.g, rgb2.b, 0);
    }

    // Resolve final calibrated segment color slots, write-mask, and palette ID for a non-empty ColorOverride.
    static void resolveColorAndPalette(uint8_t basePal, const ColorOverride& ov, const ColorCalParams& cal,
                                       uint32_t outColors[3], uint8_t& outMask, uint8_t& outPal) {
      outColors[0] = outColors[1] = outColors[2] = 0;
      outMask = 0;
      outPal  = basePal;
      if (ov.count == 0) return;

      const uint32_t c0 = cal.norm ? normalizePrimaryRgb(ov.colors[0]) : ov.colors[0];

      const bool isPaletteDriven = (basePal >= 2);  // 2..5 color palettes or >=6 fixed/custom palettes
      if (isPaletteDriven) {
        if (ov.count == 1) {
          if (basePal == 2) {
            outColors[0] = calibrateOverrideColor(c0, cal);
            outMask = 0x01;
            outPal  = 2;  // * Color 1
          } else {
            // * Color Gradient -> CRGBPalette16(ter=prim, sec=dark, prim=prim):
            // 0..8 bright->dark, 8..15 dark->bright, 15->0 bright->bright (symmetric, zero wrap cliff)
            const uint32_t primCal = calibrateOverrideColor(c0, cal);
            const uint32_t darkCal = calibrateOverrideColor(deriveDarkShadow(c0), cal);
            outColors[0] = primCal;
            outColors[1] = darkCal;
            outColors[2] = primCal;
            outMask = 0x07;
            outPal  = 4;  // * Color Gradient
          }
        } else if (ov.count == 2) {
          // * Color Gradient -> CRGBPalette16(ter=c0, sec=c1, prim=c0): symmetric seamless wrap
          const uint32_t c0Cal = calibrateOverrideColor(c0, cal);
          const uint32_t c1Cal = calibrateOverrideColor(ov.colors[1], cal);
          outColors[0] = c0Cal;
          outColors[1] = c1Cal;
          outColors[2] = c0Cal;
          outMask = 0x07;
          outPal  = 4;    // * Color Gradient
        } else {
          outColors[0] = calibrateOverrideColor(c0, cal);
          outColors[1] = calibrateOverrideColor(ov.colors[1], cal);
          outColors[2] = calibrateOverrideColor(ov.colors[2], cal);
          outMask = 0x07;
          outPal  = 4;    // * Color Gradient
        }
      } else {
        // Default palette (0) / direct-color effects: only replace explicitly supplied slots
        for (uint8_t i = 0; i < ov.count && i < 3; i++) {
          const uint32_t src = (i == 0) ? c0 : ov.colors[i];
          outColors[i] = calibrateOverrideColor(src, cal);
          outMask |= static_cast<uint8_t>(1U << i);
        }
        outPal = basePal;
      }
    }

    static float clampFloat(float v, float lo, float hi) {
      if (v < lo) return lo;
      if (v > hi) return hi;
      return v;
    }

    // Parse optional bpm/beats keys into out.
    // When resetFirst is true (fresh preset/event), clears out before applying present keys.
    // When resetFirst is false (live update), preserves untouched fields unless bpm is explicitly cleared.
    static void parseBpmFields(JsonObjectConst cmd, const __FlashStringHelper* bpmKey,
                               const __FlashStringHelper* beatsKey, BpmOverride& out, bool resetFirst) {
      if (resetFirst) {
        out.clear();
      }
      if (cmd.containsKey(bpmKey)) {
        JsonVariantConst bv = cmd[bpmKey];
        if (bv.isNull() || (bv.is<bool>() && !bv.as<bool>())) {
          out.clear();
          return;
        }
        float v = bv.as<float>();
        if (!isfinite(v) || v <= 0.0f) {
          out.clear();
          return;
        }
        out.bpm = clampFloat(v, 30.0f, 300.0f);
      }
      if (cmd.containsKey(beatsKey)) {
        JsonVariantConst btv = cmd[beatsKey];
        if (btv.isNull()) {
          out.beats = 0.0f;
        } else {
          float b = btv.as<float>();
          out.beats = (!isfinite(b) || b <= 0.0f) ? 0.0f : clampFloat(b, 0.25f, 32.0f);
        }
      }
    }

    static void setBossRuntime(uint8_t segId, const BpmOverride& ov, bool resetPhase) {
      if (segId >= NUM_SIDES) return;
      BossCheckerRuntime& rt = s_bossRt[segId];
      if (!ov.active()) {
        rt.bpm = 0.0f;
        return;
      }
      const bool wasInactive = (rt.bpm <= 0.0f);
      rt.bpm   = ov.bpm;
      rt.beats = (ov.beats > 0.0f) ? ov.beats : 4.0f;
      if (resetPhase || wasInactive) {
        rt.phaseFrac = 0.0f;
        rt.stepOdd   = false;
        rt.lastNow   = strip.now;
      }
    }

    // Solve WLED segment speed (sx: 0..255) for a target BPM & beats-per-cycle.
    // Returns true if fx has a known cyclic speed formula and outSpeed was populated;
    // returns false for static/non-cyclic effects (silently ignored).
    static bool solveSpeedForBpm(uint8_t fx, uint8_t intensity, bool check1,
                                 uint16_t segLen, uint16_t frameTime,
                                 const BpmOverride& ov, uint8_t& outSpeed) {
      if (!ov.active()) return false;
      if (fx == FX_MODE_STATIC || fx == s_ringFillFxId || fx == s_bossCheckerFxId ||
          fx == s_toastyBurstFxId || fx == s_crownPrestigeFxId) return false;
      if (segLen == 0) segLen = 1;
      if (frameTime == 0) frameTime = FRAMETIME_FIXED;

      auto effBeats = [&](float defBeats) -> float {
        return (ov.beats > 0.0f) ? ov.beats : defBeats;
      };
      auto cycleMsFor = [&](float defBeats) -> float {
        return (60000.0f * effBeats(defBeats)) / ov.bpm;
      };

      switch (fx) {
        case FX_MODE_TWO_DOTS: {
          // song_start: stepMs = map(sx, 0, 255, delay<<4, delay), cycleMs = stepMs * segLen
          const float cycleMs = cycleMsFor(1.0f);
          const float targetStep = cycleMs / static_cast<float>(segLen);
          const unsigned long delay = 1UL + ((static_cast<unsigned long>(frameTime) << 3) / segLen);
          const long maxStep = static_cast<long>(delay << 4);
          const long minStep = static_cast<long>(delay);
          const long span = maxStep - minStep;
          if (span <= 0) {
            outSpeed = 255;
            return true;
          }
          int est = static_cast<int>(floorf((static_cast<float>(maxStep) - targetStep) * 255.0f / static_cast<float>(span)));
          int bestSx = clampByte(est);
          float bestErr = 1e9f;
          for (int d = -2; d <= 2; d++) {
            int cand = clampByte(est + d);
            long actualStep = map(cand, 0, 255, maxStep, minStep);
            float err = fabsf(static_cast<float>(actualStep) - targetStep);
            if (err < bestErr) {
              bestErr = err;
              bestSx = cand;
            }
          }
          outSpeed = static_cast<uint8_t>(bestSx);
          return true;
        }

        case FX_MODE_BPM: {
          const float effBpm = ov.bpm / effBeats(1.0f);
          int s = static_cast<int>(lroundf(effBpm));
          if (s < 1) s = 1;
          outSpeed = clampByte(s);
          return true;
        }

        case FX_MODE_BLINK:
        case FX_MODE_STROBE:
        case FX_MODE_STROBE_RAINBOW:
        case FX_MODE_BLINK_RAINBOW: {
          const float cycleMs = cycleMsFor(1.0f);
          const float s = 255.0f - (cycleMs - 2.0f * static_cast<float>(frameTime)) / 20.0f;
          outSpeed = clampByte(static_cast<int>(lroundf(s)));
          return true;
        }

        case FX_MODE_BREATH:
        case FX_MODE_FADE: {
          const float cycleMs = cycleMsFor(4.0f);
          int k = static_cast<int>(lroundf(65536.0f / cycleMs)) - 10;
          if (k < 0)  k = 0;
          if (k > 31) k = 31;
          outSpeed = clampByte((k << 3) + 4);
          return true;
        }

        case FX_MODE_COLOR_WIPE:
        case FX_MODE_COLOR_WIPE_RANDOM:
        case FX_MODE_COLOR_SWEEP:
        case FX_MODE_COLOR_SWEEP_RANDOM:
        case FX_MODE_SCAN:
        case FX_MODE_DUAL_SCAN: {
          const float cycleMs = cycleMsFor(4.0f);
          const float s = 255.0f - (cycleMs - 750.0f) / 150.0f;
          outSpeed = clampByte(static_cast<int>(lroundf(s)));
          return true;
        }

        case FX_MODE_TRICOLOR_WIPE: {
          const float cycleMs = cycleMsFor(4.0f);
          const float s = 255.0f - (cycleMs - 1000.0f) / 200.0f;
          outSpeed = clampByte(static_cast<int>(lroundf(s)));
          return true;
        }

        case FX_MODE_RAINBOW:
        case FX_MODE_RAINBOW_CYCLE: {
          const float cycleMs = cycleMsFor(4.0f);
          int k = static_cast<int>(lroundf(65536.0f / cycleMs)) - 2;
          if (k < 0)  k = 0;
          if (k > 63) k = 63;
          outSpeed = clampByte((k << 2) + 2);
          return true;
        }

        case FX_MODE_RUNNING_LIGHTS:
        case FX_MODE_SAW:
        case FX_MODE_RUNNING_DUAL: {
          const float cycleMs = cycleMsFor(2.0f);
          int s = static_cast<int>(lroundf(131072.0f / cycleMs));
          if (s < 1) s = 1;
          outSpeed = clampByte(s);
          return true;
        }

        case FX_MODE_COMET:
        case FX_MODE_GRADIENT:
        case FX_MODE_LOADING: {
          const float cycleMs = cycleMsFor(2.0f);
          int k = static_cast<int>(lroundf(65536.0f / cycleMs)) - 1;
          if (k < 0)  k = 0;
          if (k > 63) k = 63;
          outSpeed = clampByte((k << 2) + 2);
          return true;
        }

        case FX_MODE_THEATER_CHASE:
        case FX_MODE_THEATER_CHASE_RAINBOW:
        case FX_MODE_RUNNING_COLOR: {
          const bool theatre = (fx != FX_MODE_RUNNING_COLOR);
          const int width = (theatre ? 3 : 1) + (intensity >> 4);
          const int period = theatre ? width : (width << 1);
          const float cycleMs = cycleMsFor(2.0f);
          const float targetStep = cycleMs / static_cast<float>(period);
          const float s = 255.0f - (targetStep - 50.0f);
          outSpeed = clampByte(static_cast<int>(lroundf(s)));
          return true;
        }

        case FX_MODE_PALETTE:
          if (!check1) return false;  // Static palette unless Animate Shift (o1) is enabled
          [[fallthrough]];
        case FX_MODE_TRICOLOR_FADE: {
          const float cycleMs = cycleMsFor(4.0f);
          int k = static_cast<int>(lroundf(65536.0f / cycleMs)) - 1;
          if (k < 0)  k = 0;
          if (k > 31) k = 31;
          outSpeed = clampByte((k << 3) + 4);
          return true;
        }

        default:
          return false;
      }
    }

    static void copyPresetValue(JsonVariantConst val, char* dst, size_t dstSize) {
      if (!dst || dstSize == 0) return;
      dst[0] = '\0';
      if (val.isNull()) return;
      if (val.is<const char*>()) {
        strlcpy(dst, val.as<const char*>(), dstSize);
      } else if (val.is<int>() || val.is<long>() || val.is<unsigned int>() || val.is<unsigned long>()) {
        snprintf(dst, dstSize, "%d", val.as<int>());
      }
    }

    struct DefaultEventTiming {
      float    sec;
      uint16_t ttInMs;
      uint16_t ttOutMs;
    };

    static bool getDefaultEventTiming(const char* name, DefaultEventTiming& out) {
      if (!name || !name[0]) return false;
      if (strcasecmp(name, "toasty") == 0) {
        out = {2.0f, 150, 450};
        return true;
      }
      if (strcasecmp(name, "personal_best") == 0) {
        out = {6.0f, 200, 1000};
        return true;
      }
      if (strcasecmp(name, "machine_record") == 0) {
        out = {8.0f, 200, 1000};
        return true;
      }
      return false;
    }

    static bool isNumericString(const char* s) {
      if (!s || !s[0]) return false;
      for (const char* p = s; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
      }
      return true;
    }

    bool readHwPinActive() const {
#ifdef WLED_QEMU_SIM
      // QEMU ESP32 does not emulate internal INPUT_PULLUP on GPIO33 (reads LOW by default,
      // which activeLow=true would invert into a permanent ON state). Idle OFF in QEMU;
      // use sim/bass/sim_bpm (or Spacebar in /sim) to simulate bass hits.
      return false;
#else
      if (allocatedPin < 0) return true;
      bool level = (digitalRead(allocatedPin) == HIGH);
      return activeLow ? !level : level;
#endif
    }

    bool getEffectiveBassActive() const {
      return simIO ? simBass : hwIoActive;
    }

    void releasePin() {
      if (allocatedPin >= 0) {
        PinManager::deallocatePin(static_cast<byte>(allocatedPin), PinOwner::UM_Unspecified);
        allocatedPin = -1;
      }
    }

    void configurePin() {
      releasePin();
      if (!enabled || ioPin < 0) return;

      if (PinManager::allocatePin(static_cast<byte>(ioPin), false, PinOwner::UM_Unspecified)) {
        allocatedPin = ioPin;
        pinMode(allocatedPin, INPUT_PULLUP);
        rawHwState = readHwPinActive();
        hwIoActive = rawHwState;
        lastRawChangeMs = millis();
      }
    }

    // Wrap-safe elapsed ms helper that clamps negative deltas (e.g. from same-tick
    // UDP commands or cross-core HTTP callbacks) to 0 instead of underflowing uint32_t.
    static unsigned long safeElapsedMs(unsigned long nowMs, unsigned long startMs) {
      const long diff = static_cast<long>(nowMs - startMs);
      return (diff > 0) ? static_cast<unsigned long>(diff) : 0UL;
    }

    uint32_t getRemainingEventMs(uint8_t s) const {
      if (s >= NUM_SIDES || !sides[s].eventActive || sides[s].eventDurationMs == 0) return 0;
      if (sides[s].bootPendingTimer) return sides[s].eventDurationMs;
      const unsigned long elapsed = safeElapsedMs(millis(), sides[s].eventStartMs);
      return (elapsed >= sides[s].eventDurationMs) ? 0 : (sides[s].eventDurationMs - elapsed);
    }

    // Read-only scan of /presets.json into RAM cache (name->ID table + full JSON up to 16KB
    // for zero-flash-I/O preset switching during gameplay & QEMU emulation).
    bool refreshPresetCache() {
      if (!requestJSONBufferLock(JSON_LOCK_PRESET_NAME)) return false;

      if (doCloseFile) closeFile();
      presetsFileCache = "";
      char fileName[33];
      strncpy_P(fileName, getPresetsFileName(true), sizeof(fileName) - 1);
      fileName[sizeof(fileName) - 1] = '\0';
      File pf = WLED_FS.open(fileName, "r");
      if (pf) {
        const size_t sz = pf.size();
        if (sz > 0 && sz <= MAX_PRESETS_RAM_CACHE) {
          presetsFileCache.reserve(sz + 1);
          uint8_t buf[256];
          while (pf.available()) {
            size_t n = pf.read(buf, sizeof(buf));
            if (n == 0) break;
            presetsFileCache.concat(reinterpret_cast<const char*>(buf), n);
          }
        }
        pf.close();
      }

      StaticJsonDocument<64> filter;
      filter["*"]["n"] = true;

      presetCache.clear();
      bool parsed = false;
      if (presetsFileCache.length() > 0) {
        pDoc->clear();
        DeserializationError err = deserializeJson(*pDoc, presetsFileCache.c_str(), DeserializationOption::Filter(filter));
        parsed = !err;
        if (!parsed) presetsFileCache = "";
      }
      if (!parsed) {
        parsed = readObjectFromFile(getPresetsFileName(true), nullptr, pDoc, &filter);
      }

      if (parsed) {
        JsonObject root = pDoc->as<JsonObject>();
        for (JsonPair kv : root) {
          int id = atoi(kv.key().c_str());
          if (id <= 0 || id > 250) continue;
          const char* pname = kv.value()["n"];
          if (pname && pname[0]) {
            PresetEntry entry;
            entry.id = static_cast<uint8_t>(id);
            strlcpy(entry.name, pname, NAME_LEN);
            presetCache.push_back(entry);
          }
        }
      }

      releaseJSONBufferLock();
      cachedPresetsModTime = presetsModifiedTime;
      cacheLoaded = true;
      // Presets file changed (e.g. edited in UI) -> allow re-applying edited presets
      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        sides[s].appliedPresetId        = 0;
        sides[s].appliedPresetPal       = 0;
        sides[s].appliedPresetFx        = 0;
        sides[s].appliedPresetSpeed     = DEFAULT_SPEED;
        sides[s].appliedPresetIntensity = DEFAULT_INTENSITY;
        sides[s].appliedPresetCheck1    = false;
        sides[s].appliedColor.clear();
        sides[s].appliedBpm.clear();
        s_bossRt[s].bpm = 0.0f;
      }
      return true;
    }

    uint8_t resolvePresetId(const char* nameOrId) const {
      if (!nameOrId || !nameOrId[0]) return 0;
      if (isNumericString(nameOrId)) {
        int id = atoi(nameOrId);
        return (id >= 1 && id <= 250) ? static_cast<uint8_t>(id) : 0;
      }
      for (const auto& entry : presetCache) {
        if (strcasecmp(entry.name, nameOrId) == 0) {
          return entry.id;
        }
      }
      return 0;
    }

    // Load preset JSON from RAM cache / flash (read-only), strip global & physical seg keys,
    // optionally apply RAM color/palette and BPM overrides, and apply strictly to targetSeg.
    // Returns true when handled (or unresolvable so we don't spin); false only if JSON lock was busy.
    bool applyPresetToSegment(const char* nameOrId, const ColorOverride& colorOv, const BpmOverride& bpmOv,
                              uint8_t targetSeg, uint16_t transitionMs, bool allowMultiSeg, bool forceReset = false) {
      if (targetSeg >= strip.getSegmentsNum()) return true;

      uint8_t presetId = resolvePresetId(nameOrId);
      if (presetId == 0) {
        DEBUG_PRINTF_P(PSTR("[itg_subs] Preset not found: %s\n"), nameOrId ? nameOrId : "(null)");
        return true;
      }

      const ColorCalParams curCal = currentColorCal();

      if (targetSeg < NUM_SIDES && sides[targetSeg].appliedPresetId == presetId) {
        const bool colorSame = (sides[targetSeg].appliedColor == colorOv) &&
                               (colorOv.count == 0 || sides[targetSeg].appliedCal == curCal);
        const bool bpmSame   = (sides[targetSeg].appliedBpm == bpmOv);

        // Already running this exact preset, color, & BPM override -> no-op unless re-triggering a game_event
        if (colorSame && bpmSame) {
          if (!forceReset) {
            return true;
          }
          Segment& seg = strip.getSegment(targetSeg);
          applyingInternal = true;
          if (transitionMs > 0) {
            strip.setTransition(transitionMs);
            jsonTransitionOnce = true;
          }
          seg.markForReset();
          applyingInternal = false;
          strip.trigger();
          return true;
        }

        // Fast path: same preset, color unchanged or can crossfade in place, and/or BPM changed ->
        // update in place without markForReset() (unless forceReset) or flash reload.
        // (If color changed to empty or shrank on basePal < 2, fall through to reload saved slots.)
        const uint8_t basePal = sides[targetSeg].appliedPresetPal;
        const bool colorCanFastPath = colorSame ||
          (colorOv.count > 0 && (basePal >= 2 || colorOv.count >= sides[targetSeg].appliedColor.count));

        if (colorCanFastPath) {
          Segment& seg = strip.getSegment(targetSeg);
          applyingInternal = true;

          if (!colorSame) {
            uint32_t outColors[3];
            uint8_t  outMask = 0;
            uint8_t  outPal  = basePal;
            resolveColorAndPalette(basePal, colorOv, curCal, outColors, outMask, outPal);

            strip.setTransition(transitionMs);
            jsonTransitionOnce = true;
            for (uint8_t i = 0; i < 3; i++) {
              if (outMask & (1U << i)) {
                seg.setColor(i, outColors[i]);
              }
            }
            seg.setPalette(outPal);
          }

          if (!bpmSame) {
            const uint8_t fx = sides[targetSeg].appliedPresetFx;
            if (fx == s_bossCheckerFxId) {
              setBossRuntime(targetSeg, bpmOv, forceReset);
            } else {
              setBossRuntime(targetSeg, BpmOverride{}, false);
              uint8_t newSpeed = sides[targetSeg].appliedPresetSpeed;
              if (bpmOv.active()) {
                uint8_t solved = 0;
                if (solveSpeedForBpm(fx, sides[targetSeg].appliedPresetIntensity,
                                     sides[targetSeg].appliedPresetCheck1,
                                     seg.virtualLength(), strip.getFrameTime(), bpmOv, solved)) {
                  newSpeed = solved;
                }
              }
              seg.speed = newSpeed;
            }
          }

          if (forceReset) {
            seg.markForReset();
          }

          stateUpdated(CALL_MODE_NO_NOTIFY);
          applyingInternal = false;
          sides[targetSeg].appliedColor = colorOv;
          sides[targetSeg].appliedCal   = curCal;
          sides[targetSeg].appliedBpm   = bpmOv;
          strip.trigger();
          return true;
        }
      }

      if (!requestJSONBufferLock(JSON_LOCK_PRESET_LOAD)) return false;

      JsonObject fdo;
      bool loaded = false;
      if (presetsFileCache.length() > 0) {
        char idStr[8];
        snprintf(idStr, sizeof(idStr), "%u", presetId);
        StaticJsonDocument<64> filter;
        filter[idStr] = true;
        pDoc->clear();
        DeserializationError err = deserializeJson(*pDoc, presetsFileCache.c_str(), DeserializationOption::Filter(filter));
        if (!err) {
          fdo = (*pDoc)[idStr].as<JsonObject>();
          loaded = !fdo.isNull();
        }
      }
      if (!loaded) {
        loaded = readObjectFromFileUsingId(getPresetsFileName(true), presetId, pDoc);
        if (loaded) fdo = pDoc->as<JsonObject>();
      }

      if (loaded) {
        JsonVariant segVar = fdo["seg"];
        JsonObject targetSegObj;
        bool hasValidSeg = false;

        if (segVar.is<JsonArray>()) {
          JsonArray segArr = segVar.as<JsonArray>();
          int keepIdx = -1;

          // If applying to both sides and preset defines an explicit entry for targetSeg, prefer it
          if (allowMultiSeg) {
            for (int i = 0; i < static_cast<int>(segArr.size()); i++) {
              JsonObject elem = segArr[i];
              if (elem.isNull()) continue;
              if (!elem["stop"].isNull() && elem["stop"].as<int>() == 0 && elem.size() <= 2) continue;
              if (!elem["id"].isNull() && elem["id"].as<int>() == targetSeg) {
                keepIdx = i;
                break;
              }
            }
          }

          // Fallback (and always for single-side remapping): use first valid segment as template
          if (keepIdx < 0) {
            for (int i = 0; i < static_cast<int>(segArr.size()); i++) {
              JsonObject elem = segArr[i];
              if (elem.isNull()) continue;
              if (!elem["stop"].isNull() && elem["stop"].as<int>() == 0 && elem.size() <= 2) continue;
              keepIdx = i;
              break;
            }
          }

          if (keepIdx >= 0) {
            for (int i = static_cast<int>(segArr.size()) - 1; i >= 0; i--) {
              if (i != keepIdx) segArr.remove(i);
            }
            targetSegObj = segArr[0];
            cleanSegmentForRemap(targetSegObj, targetSeg);
            hasValidSeg = true;
          }
        } else if (segVar.is<JsonObject>()) {
          targetSegObj = segVar.as<JsonObject>();
          cleanSegmentForRemap(targetSegObj, targetSeg);
          hasValidSeg = true;
        }

        if (hasValidSeg) {
          const uint8_t presetPal       = static_cast<uint8_t>(targetSegObj["pal"] | 0);
          const uint8_t presetFx        = static_cast<uint8_t>(targetSegObj["fx"] | 0);
          const uint8_t presetSpeed     = targetSegObj.containsKey("sx") ? clampByte(targetSegObj["sx"].as<int>()) : DEFAULT_SPEED;
          const uint8_t presetIntensity = targetSegObj.containsKey("ix") ? clampByte(targetSegObj["ix"].as<int>()) : DEFAULT_INTENSITY;
          const bool    presetCheck1    = targetSegObj.containsKey("o1") ? targetSegObj["o1"].as<bool>() : (presetFx == FX_MODE_PALETTE);

          if (colorOv.count > 0) {
            uint32_t outColors[3];
            uint8_t  outMask = 0;
            uint8_t  outPal  = presetPal;
            resolveColorAndPalette(presetPal, colorOv, curCal, outColors, outMask, outPal);

            // Preserve any preset color slots that are not overridden
            uint32_t merged[3]  = {0, 0, 0};
            bool     hasSlot[3] = {false, false, false};
            JsonArrayConst existingCol = targetSegObj["col"];
            if (!existingCol.isNull()) {
              for (uint8_t i = 0; i < 3 && i < existingCol.size(); i++) {
                uint32_t c = 0;
                if (parseSingleColor(existingCol[i], c)) {
                  merged[i]  = c;
                  hasSlot[i] = true;
                }
              }
            }
            for (uint8_t i = 0; i < 3; i++) {
              if (outMask & (1U << i)) {
                merged[i]  = outColors[i];
                hasSlot[i] = true;
              }
            }

            uint8_t maxSlots = 0;
            for (uint8_t i = 0; i < 3; i++) {
              if (hasSlot[i]) maxSlots = i + 1;
            }
            targetSegObj.remove("col");
            JsonArray colArr = targetSegObj.createNestedArray("col");
            for (uint8_t i = 0; i < maxSlots; i++) {
              JsonArray slotArr = colArr.createNestedArray();
              if (hasSlot[i]) {
                slotArr.add(R(merged[i]));
                slotArr.add(G(merged[i]));
                slotArr.add(B(merged[i]));
                slotArr.add(W(merged[i]));
              }
            }
            targetSegObj["pal"] = outPal;
          }

          if (presetFx == s_bossCheckerFxId) {
            setBossRuntime(targetSeg, bpmOv, true);
          } else {
            setBossRuntime(targetSeg, BpmOverride{}, false);
            if (bpmOv.active()) {
              uint8_t solvedSpeed = 0;
              if (solveSpeedForBpm(presetFx, presetIntensity, presetCheck1,
                                   strip.getSegment(targetSeg).virtualLength(),
                                   strip.getFrameTime(), bpmOv, solvedSpeed)) {
                targetSegObj["sx"] = solvedSpeed;
              }
            }
          }

          // Strip top-level keys so global master brightness, power/relay, and other segs stay intact
          fdo.remove("bri");
          fdo.remove("on");
          fdo.remove("ps");
          fdo.remove("pl");
          fdo.remove("playlist");
          fdo.remove("mainseg");
          fdo.remove("ledmap");
          fdo.remove("transition");
          fdo.remove("tt");
          fdo.remove("nl");
          fdo.remove("udpn");
          fdo.remove("n");
          fdo.remove("ql");
          fdo.remove("win");
          fdo.remove(FPSTR(_jsonKey));

          transitionDelay = transitionMs;
          strip.setTransition(transitionMs);
          jsonTransitionOnce = true;
          applyingInternal = true;
          deserializeState(fdo, CALL_MODE_NO_NOTIFY);
          strip.getSegment(targetSeg).markForReset();
          applyingInternal = false;
          if (targetSeg < NUM_SIDES) {
            sides[targetSeg].appliedPresetId        = presetId;
            sides[targetSeg].appliedPresetPal       = presetPal;
            sides[targetSeg].appliedPresetFx        = presetFx;
            sides[targetSeg].appliedPresetSpeed     = presetSpeed;
            sides[targetSeg].appliedPresetIntensity = presetIntensity;
            sides[targetSeg].appliedPresetCheck1    = presetCheck1;
            sides[targetSeg].appliedColor           = colorOv;
            sides[targetSeg].appliedCal             = curCal;
            sides[targetSeg].appliedBpm             = bpmOv;
          }
        }
      }

      releaseJSONBufferLock();
      strip.trigger();
      return true;
    }

    static void cleanSegmentForRemap(JsonObject& segObj, uint8_t targetSeg) {
      // Preserve each strip's physical bounds, CCW/CW orientation, offset, name, and UI selection
      segObj.remove("start");
      segObj.remove("stop");
      segObj.remove("len");
      segObj.remove("startY");
      segObj.remove("stopY");
      segObj.remove("rev");
      segObj.remove("rY");
      segObj.remove("mi");
      segObj.remove("tp");
      segObj.remove("of");
      segObj.remove("n");
      segObj.remove("sel");
      segObj.remove("rpt");

      segObj["id"] = targetSeg;
      segObj["on"] = true;
    }

    void queueSidePreset(uint8_t s, const char* presetName, const ColorOverride& colorOv,
                         const BpmOverride& bpmOv, uint16_t transitionMs, bool allowMultiSeg,
                         bool forceReset = false) {
      if (s >= NUM_SIDES || !presetName || !presetName[0]) return;
      strlcpy(sides[s].pendingPreset, presetName, NAME_LEN);
      sides[s].pendingColor         = colorOv;
      sides[s].pendingBpm           = bpmOv;
      sides[s].pendingTransitionMs  = transitionMs;
      sides[s].pendingAllowMultiSeg = allowMultiSeg;
      sides[s].pendingForceReset    = forceReset;
      sides[s].pendingApply         = true;
    }

    void reapplyActiveColorOverrides(uint16_t transitionMs) {
      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        SideState& st = sides[s];
        if (st.pendingApply) continue;
        if (st.eventActive) {
          if (st.eventColor.count > 0 && st.eventPreset[0]) {
            queueSidePreset(s, st.eventPreset, st.eventColor, st.eventBpm, transitionMs, true, false);
          }
        } else if (st.baseColor.count > 0 && st.basePreset[0]) {
          queueSidePreset(s, st.basePreset, st.baseColor, st.baseBpm, transitionMs, true, false);
        }
      }
    }

    void applyCommandToSide(uint8_t s, JsonObjectConst cmd, bool allowMultiSeg) {
      if (s >= NUM_SIDES || cmd.isNull()) return;

      const bool hasTtIn = !cmd[F("tt_in")].isNull();
      const bool hasTt   = !cmd[F("tt")].isNull();
      uint16_t ttInMs = hasTtIn ? cmd[F("tt_in")].as<uint16_t>() : (hasTt ? cmd[F("tt")].as<uint16_t>() : 0);

      // 1) Timed game_event (uses per-event fallback defaults for toasty/personal_best/machine_record if omitted)
      if (!cmd[F("game_event")].isNull()) {
        char evtBuf[NAME_LEN];
        copyPresetValue(cmd[F("game_event")], evtBuf, sizeof(evtBuf));
        if (!evtBuf[0]) return;

        DefaultEventTiming defTiming{0.0f, 0, 0};
        const bool hasDef = getDefaultEventTiming(evtBuf, defTiming);

        float sec = !cmd[F("sec")].isNull() ? cmd[F("sec")].as<float>() : (hasDef ? defTiming.sec : 0.0f);
        if (sec <= 0.0f) return;  // Guard: game_event requires a positive duration

        const uint16_t evtTtInMs  = (hasTtIn || hasTt) ? ttInMs : (hasDef ? defTiming.ttInMs : 0);
        const uint16_t evtTtOutMs = !cmd[F("tt_out")].isNull() ? cmd[F("tt_out")].as<uint16_t>() : (hasDef ? defTiming.ttOutMs : 0);

        SideState& st = sides[s];
        st.eventActive      = true;
        st.bootPendingTimer = false;
        strlcpy(st.eventPreset, evtBuf, NAME_LEN);
        st.eventColor.clear();
        if (cmd.containsKey(F("col"))) {
          parseColorOverride(cmd[F("col")], st.eventColor);
        }
        parseBpmFields(cmd, F("bpm"), F("beats"), st.eventBpm, true);
        st.eventStartMs    = millis();
        st.eventDurationMs = static_cast<uint32_t>(sec * 1000.0f);
        st.eventOutroMs    = evtTtOutMs;

        st.nextColor.clear();
        st.nextBpm.clear();
        if (!cmd[F("next_preset")].isNull()) {
          copyPresetValue(cmd[F("next_preset")], st.nextPreset, sizeof(st.nextPreset));
          st.hasNextPreset = (st.nextPreset[0] != '\0');
          if (cmd.containsKey(F("next_col"))) {
            parseColorOverride(cmd[F("next_col")], st.nextColor);
          }
          parseBpmFields(cmd, F("next_bpm"), F("next_beats"), st.nextBpm, true);
        } else {
          st.hasNextPreset = false;
          st.nextPreset[0] = '\0';
        }

        if (!cmd[F("next_io_toggle")].isNull()) {
          st.hasNextIoToggle = true;
          st.nextIoToggle    = cmd[F("next_io_toggle")].as<bool>();
        } else {
          st.hasNextIoToggle = false;
        }

#ifdef WLED_QEMU_SIM
        if (st.hasNextPreset) {
          if (st.nextBpm.active()) {
            st.nextQemuGameplayBpm = st.nextBpm.bpm;
          } else if (st.eventBpm.active()) {
            st.nextQemuGameplayBpm = st.eventBpm.bpm;
          } else {
            const bool targetIo = st.hasNextIoToggle ? st.nextIoToggle : st.baseIoToggle;
            st.nextQemuGameplayBpm = targetIo ? st.qemuGameplayBpm : 0.0f;
          }
        } else {
          st.nextQemuGameplayBpm = 0.0f;
        }
#endif

        queueSidePreset(s, st.eventPreset, st.eventColor, st.eventBpm, evtTtInMs, allowMultiSeg, true);
        return;
      }

      // 2) Base state update (preset, io_toggle, col, and/or bpm/beats)
      const bool hasPreset   = !cmd[F("preset")].isNull();
      const bool hasIoToggle = !cmd[F("io_toggle")].isNull();
      const bool hasCol      = cmd.containsKey(F("col"));
      const bool hasBpm      = cmd.containsKey(F("bpm")) || cmd.containsKey(F("beats"));
      if (!hasPreset && !hasIoToggle && !hasCol && !hasBpm) return;

      SideState& st = sides[s];

      // Color-only and/or BPM-only update (e.g. live theme color or tempo tweak):
      // update baseColor/baseBpm without disturbing an active game_event or baseIoToggle.
      if (!hasPreset && !hasIoToggle && (hasCol || hasBpm)) {
        if (hasCol) {
          parseColorOverride(cmd[F("col")], st.baseColor);
        }
        if (hasBpm) {
          parseBpmFields(cmd, F("bpm"), F("beats"), st.baseBpm, false);
#ifdef WLED_QEMU_SIM
          st.qemuGameplayBpm = st.baseBpm.active() ? st.baseBpm.bpm : 0.0f;
#endif
        }
        if (!st.eventActive) {
          queueSidePreset(s, st.basePreset, st.baseColor, st.baseBpm, ttInMs, allowMultiSeg);
        }
        return;
      }

      // Preset and/or io_toggle update cancels any active game_event
      bool wasEvent = st.eventActive;
      st.eventActive      = false;
      st.bootPendingTimer = false;
      st.eventPreset[0]   = '\0';
      st.eventColor.clear();
      st.eventBpm.clear();
      st.eventDurationMs = 0;
      st.eventOutroMs    = 0;
      st.hasNextPreset   = false;
      st.nextColor.clear();
      st.nextBpm.clear();
      st.hasNextIoToggle = false;
#ifdef WLED_QEMU_SIM
      st.nextQemuGameplayBpm = 0.0f;
#endif

      if (hasIoToggle) {
        st.baseIoToggle = cmd[F("io_toggle")].as<bool>();
      }

      if (hasPreset) {
        char psBuf[NAME_LEN];
        copyPresetValue(cmd[F("preset")], psBuf, sizeof(psBuf));
        if (psBuf[0]) {
          strlcpy(st.basePreset, psBuf, NAME_LEN);
          if (!hasIoToggle && strcasecmp(psBuf, "brightness_preview") == 0) {
            st.baseIoToggle = false;
          }
          if (hasCol) {
            parseColorOverride(cmd[F("col")], st.baseColor);
          } else {
            // Omitting col on a preset switch restores the preset's saved default colors
            st.baseColor.clear();
          }
          if (hasBpm) {
            parseBpmFields(cmd, F("bpm"), F("beats"), st.baseBpm, true);
          } else {
            // Omitting bpm on a preset switch restores the preset's saved default speed
            st.baseBpm.clear();
          }
#ifdef WLED_QEMU_SIM
          st.qemuGameplayBpm = st.baseBpm.active() ? st.baseBpm.bpm : 0.0f;
#endif
          queueSidePreset(s, st.basePreset, st.baseColor, st.baseBpm, ttInMs, allowMultiSeg);
        }
      } else {
        if (hasCol) {
          parseColorOverride(cmd[F("col")], st.baseColor);
        }
        if (hasBpm) {
          parseBpmFields(cmd, F("bpm"), F("beats"), st.baseBpm, false);
#ifdef WLED_QEMU_SIM
          st.qemuGameplayBpm = st.baseBpm.active() ? st.baseBpm.bpm : 0.0f;
#endif
        }
#ifdef WLED_QEMU_SIM
        else if (!st.baseIoToggle) {
          st.qemuGameplayBpm = 0.0f;
        }
#endif
        if (wasEvent || hasCol || hasBpm) {
          queueSidePreset(s, st.basePreset, st.baseColor, st.baseBpm, ttInMs, allowMultiSeg);
        }
      }
    }

    void startCtrlUdp() {
      if (ctrlUdpStarted || !WLED_CONNECTED) return;
      if (ctrlUdp.begin(ITG_SUBS_CTRL_UDP_PORT)) {
        ctrlUdpStarted = true;
        Serial.printf("[itg_subs] Listening for UDP JSON control on port %u\n",
                      static_cast<unsigned>(ITG_SUBS_CTRL_UDP_PORT));
      }
    }

    void sendCtrlUdpAck(IPAddress remoteIp, uint16_t remotePort, uint32_t seq, const char* flag = nullptr) {
      char ack[64];
      int len;
      if (flag && flag[0]) {
        len = snprintf(ack, sizeof(ack), "{\"ok\":1,\"seq\":%lu,\"%s\":1}",
                       static_cast<unsigned long>(seq), flag);
      } else {
        len = snprintf(ack, sizeof(ack), "{\"ok\":1,\"seq\":%lu}",
                       static_cast<unsigned long>(seq));
      }
      if (len > 0 && len < static_cast<int>(sizeof(ack))) {
        ctrlUdp.beginPacket(remoteIp, remotePort);
        ctrlUdp.write(reinterpret_cast<const uint8_t*>(ack), static_cast<size_t>(len));
        ctrlUdp.endPacket();
      }
    }

    void pollCtrlUdp() {
      if (!ctrlUdpStarted) {
        if (WLED_CONNECTED) startCtrlUdp();
        if (!ctrlUdpStarted) return;
      }
      int pktLen = 0;
      uint8_t drained = 0;
      while (drained < 16 && (pktLen = ctrlUdp.parsePacket()) > 0) {
        drained++;
        IPAddress remoteIp = ctrlUdp.remoteIP();
        uint16_t remotePort = ctrlUdp.remotePort();
        if (pktLen <= 1 || pktLen > 1024) {
          ctrlUdp.flush();
          continue;
        }
        char buf[1025];
        int n = ctrlUdp.read(buf, pktLen);
        ctrlUdp.flush();
        if (n <= 1) continue;
        buf[n] = '\0';

        DynamicJsonDocument doc(1536);
        DeserializationError err = deserializeJson(doc, buf, static_cast<size_t>(n));
        if (err || !doc.is<JsonObject>()) continue;

        JsonObject root = doc.as<JsonObject>();
        const uint32_t seq = root[F("seq")] | 0UL;
        const uint32_t gen = root[F("gen")] | 0UL;
        bool shouldApply = true;
        const char* ackFlag = nullptr;

        if (seq > 0) {
          if (gen != lastCtrlUdpGen) {
            lastCtrlUdpGen = gen;
            lastCtrlUdpSeq = seq;
          } else if (seq == lastCtrlUdpSeq) {
            shouldApply = false;
            ackFlag = "dup";
          } else if (static_cast<int32_t>(seq - lastCtrlUdpSeq) < 0) {
            shouldApply = false;
            ackFlag = "stale";
          } else {
            lastCtrlUdpSeq = seq;
          }
        }

        ctrlUdpPackets++;
        if (shouldApply) {
          readFromJsonState(root);
        }
        sendCtrlUdpAck(remoteIp, remotePort, seq, ackFlag);
      }
    }

#ifdef WLED_QEMU_SIM
    void startBassUdp() {
      if (udpStarted || !WLED_CONNECTED) return;
      if (bassUdp.begin(ITG_SUBS_UDP_PORT)) {
        udpStarted = true;
        Serial.printf("[itg_subs] Listening for 1-byte UDP bass on port %u\n",
                      static_cast<unsigned>(ITG_SUBS_UDP_PORT));
      }
    }

    void pollBassUdp() {
      if (!udpStarted) {
        if (WLED_CONNECTED) startBassUdp();
        if (!udpStarted) return;
      }
      bool gotUdp = false;
      bool latestBass = simBass;
      int pktLen = 0;
      uint8_t drained = 0;
      while (drained < 64 && (pktLen = bassUdp.parsePacket()) > 0) {
        drained++;
        uint8_t buf[16];
        int toRead = (pktLen < static_cast<int>(sizeof(buf))) ? pktLen : static_cast<int>(sizeof(buf));
        int n = bassUdp.read(buf, toRead);
        if (n >= 1) {
          latestBass = (buf[0] != 0);
          gotUdp = true;
        }
        bassUdp.flush();
      }
      if (gotUdp) {
        const bool changed = (!simIO || simBpm != 0 || simBass != latestBass);
        simIO            = true;
        simBpm           = 0;
        simBass          = latestBass;
        autoSimBpm       = false;
        manualSimBpmMode = false;
        if (changed) {
          strip.trigger();
        }
      }
    }

    void syncQemuAutoSimBpm(unsigned long now, bool resetBeatPhase = false) {
      // Never fight manual bass mode (explicit HTTP bass / sim_bpm:0 / UDP bridge)
      if (simIO && !autoSimBpm) return;

      float activeBpm   = 0.0f;
      bool  anyIoToggle = false;
      bool  anyEvent    = false;

      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        const SideState& st = sides[s];
        if (st.eventActive) {
          anyEvent = true;
          const bool nextIo = st.hasNextIoToggle ? st.nextIoToggle : st.baseIoToggle;
          if (nextIo && st.nextQemuGameplayBpm > activeBpm) {
            activeBpm = st.nextQemuGameplayBpm;
          } else if (manualSimBpmMode && st.eventBpm.active() && st.eventBpm.bpm > activeBpm) {
            activeBpm = st.eventBpm.bpm;
          }
          continue;
        }
        if (st.baseIoToggle) {
          anyIoToggle = true;
          const float b = st.baseBpm.active() ? st.baseBpm.bpm : st.qemuGameplayBpm;
          if (b > activeBpm) activeBpm = b;
        } else if (manualSimBpmMode) {
          const float b = st.baseBpm.active() ? st.baseBpm.bpm : st.qemuGameplayBpm;
          if (b > activeBpm) activeBpm = b;
        }
      }

      if (activeBpm > 0.0f) {
        int clamped = static_cast<int>(lroundf(activeBpm));
        if (clamped < 30)  clamped = 30;
        if (clamped > 300) clamped = 300;
        const uint16_t targetBpm = static_cast<uint16_t>(clamped);
        if (!simIO || simBpm != targetBpm || resetBeatPhase) {
          simIO           = true;
          autoSimBpm      = true;
          simBpm          = targetBpm;
          simBass         = true;
          lastSimToggleMs = now;
          strip.trigger();
        }
      } else if (autoSimBpm && !manualSimBpmMode && !anyEvent) {
        if (!anyIoToggle || activeBpm <= 0.0f) {
          simIO      = false;
          autoSimBpm = false;
          simBpm     = 0;
          simBass    = false;
          strip.trigger();
        }
      }
    }
#endif

  public:
    void setup() override {
      if (!effectRegistered) {
        s_ringFillFxId      = strip.addEffect(255, &mode_itg_ring_fill,      _data_FX_MODE_ITG_RING_FILL);
        s_bossCheckerFxId   = strip.addEffect(255, &mode_itg_boss_checker,   _data_FX_MODE_ITG_BOSS_CHECKER);
        s_toastyBurstFxId   = strip.addEffect(255, &mode_itg_toasty_burst,   _data_FX_MODE_ITG_TOASTY_BURST);
        s_crownPrestigeFxId = strip.addEffect(255, &mode_itg_crown_prestige, _data_FX_MODE_ITG_CROWN_PRESTIGE);
        effectRegistered = true;
      }

      // Safe boot defaults: hardware IO33 mode (simulation OFF), stock_itg + io_toggle=true
      simIO                        = false;
      simBass                      = false;
      simBpm                       = 0;
      lastSimToggleMs              = 0;
      ctrlUdpStarted               = false;
      lastCtrlUdpGen               = 0;
      lastCtrlUdpSeq               = 0;
      ctrlUdpPackets               = 0;
#ifdef WLED_QEMU_SIM
      autoSimBpm                   = false;
      manualSimBpmMode             = false;
      udpStarted                   = false;
#endif
      preserveAppliedOnStateChange = false;
      configurePin();

      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        strlcpy(sides[s].basePreset, defaultPreset.c_str(), NAME_LEN);
        sides[s].baseIoToggle = true;
        sides[s].baseColor.clear();
        sides[s].baseBpm.clear();
        sides[s].eventActive      = false;
        sides[s].bootPendingTimer = false;
        sides[s].eventPreset[0]   = '\0';
        sides[s].eventColor.clear();
        sides[s].eventBpm.clear();
        sides[s].eventDurationMs  = 0;
        sides[s].eventOutroMs     = 0;
        sides[s].hasNextPreset    = false;
        sides[s].nextPreset[0]    = '\0';
        sides[s].nextColor.clear();
        sides[s].nextBpm.clear();
        sides[s].hasNextIoToggle  = false;
        sides[s].appliedPresetId        = 0;
        sides[s].appliedPresetPal       = 0;
        sides[s].appliedPresetFx        = 0;
        sides[s].appliedPresetSpeed     = DEFAULT_SPEED;
        sides[s].appliedPresetIntensity = DEFAULT_INTENSITY;
        sides[s].appliedPresetCheck1    = false;
        sides[s].appliedColor.clear();
        sides[s].appliedBpm.clear();
#ifdef WLED_QEMU_SIM
        sides[s].qemuGameplayBpm        = 0.0f;
        sides[s].nextQemuGameplayBpm    = 0.0f;
#endif
        s_bossRt[s] = BossCheckerRuntime{};
        if (enabled && bootAnimPreset.length() > 0 && bootAnimSec > 0.0f) {
          sides[s].eventActive      = true;
          sides[s].bootPendingTimer = true;
          strlcpy(sides[s].eventPreset, bootAnimPreset.c_str(), NAME_LEN);
          sides[s].eventStartMs     = millis();
          sides[s].eventDurationMs  = static_cast<uint32_t>(bootAnimSec * 1000.0f);
          sides[s].eventOutroMs     = 300;
          queueSidePreset(s, sides[s].eventPreset, sides[s].eventColor, sides[s].eventBpm, 0, true, true);
        } else if (enabled && sides[s].basePreset[0]) {
          queueSidePreset(s, sides[s].basePreset, sides[s].baseColor, sides[s].baseBpm, 0, true);
        }
      }

      bootLoopTicks = 0;
      setupDoneMs   = millis();
      initDone = true;
      strip.trigger();
    }

    void connected() override {
      startCtrlUdp();
#ifdef WLED_QEMU_SIM
      startBassUdp();
#endif
    }

    void loop() override {
      if (!initDone || !enabled) return;

      preserveAppliedOnStateChange = false;
      unsigned long now = millis();
      if (bootLoopTicks < 255) bootLoopTicks++;

      // Keep preset name->ID cache synchronized with WLED UI edits (read-only)
      if (!cacheLoaded || presetsModifiedTime != cachedPresetsModTime) {
        if (safeElapsedMs(now, lastCacheRetryMs) >= 250) {
          lastCacheRetryMs = now;
          refreshPresetCache();
        }
      }

      // Poll low-latency UDP JSON control packets (port 21327) before applying queued presets
      pollCtrlUdp();

#ifdef WLED_QEMU_SIM
      // Drain any 1-byte UDP bass packets before driving the oscillator
      pollBassUdp();
#endif

      // Refresh timestamp after cache I/O & UDP command handling so newly started
      // game_event or sim_bpm timers never compare against a stale `now < startMs`.
      now = millis();

      // Poll hardware IO33 or drive drift-free BPM simulation oscillator (50% duty cycle at simBpm)
      if (simIO) {
        if (simBpm >= 30) {
          const uint64_t halfBeats = (static_cast<uint64_t>(safeElapsedMs(now, lastSimToggleMs)) * static_cast<uint64_t>(simBpm)) / 30000ULL;
          const bool wantBass = ((halfBeats & 1ULL) == 0ULL);
          if (wantBass != simBass) {
            simBass = wantBass;
            strip.trigger();
          }
        }
      } else if (allocatedPin >= 0) {
        bool active = readHwPinActive();
        if (active != rawHwState) {
          rawHwState = active;
          lastRawChangeMs = now;
        }
        if (rawHwState != hwIoActive && (safeElapsedMs(now, lastRawChangeMs) >= debounceMs)) {
          hwIoActive = rawHwState;
          strip.trigger();
        }
      }

      // Check per-side timed game_event expirations
      bool anyEventExpired = false;
      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        SideState& st = sides[s];
        if (st.eventActive && !st.bootPendingTimer && st.eventDurationMs > 0 && (safeElapsedMs(now, st.eventStartMs) >= st.eventDurationMs)) {
          anyEventExpired    = true;
          st.eventActive     = false;
          st.eventPreset[0]  = '\0';
          st.eventColor.clear();
          st.eventBpm.clear();
          st.eventDurationMs = 0;

          if (st.hasNextPreset && st.nextPreset[0]) {
            strlcpy(st.basePreset, st.nextPreset, NAME_LEN);
            st.baseColor = st.nextColor;
            st.baseBpm   = st.nextBpm;
#ifdef WLED_QEMU_SIM
            st.qemuGameplayBpm = st.nextQemuGameplayBpm;
#endif
          }
          if (st.hasNextIoToggle) {
            st.baseIoToggle = st.nextIoToggle;
          }
          const uint16_t outroMs = st.eventOutroMs;
          st.hasNextPreset   = false;
          st.nextColor.clear();
          st.nextBpm.clear();
          st.hasNextIoToggle = false;
          st.eventOutroMs    = 0;
#ifdef WLED_QEMU_SIM
          st.nextQemuGameplayBpm = 0.0f;
#endif

          // Transition back to base preset (+ baseColor / baseBpm) using configured tt_out (0ms default)
          queueSidePreset(s, st.basePreset, st.baseColor, st.baseBpm, outroMs, true);
          strip.trigger();
        }
      }
#ifdef WLED_QEMU_SIM
      if (anyEventExpired) {
        syncQemuAutoSimBpm(now, true);
      }
#else
      (void)anyEventExpired;
#endif

      // Apply pending remapped presets (only once preset cache is loaded so names resolve).
      // Wait for WLED's own handlePresets() boot preset pass on loop tick 1 so it creates both
      // segments and does not overwrite our boot animation right after we apply it.
      if (cacheLoaded) {
        const bool wledBootDone = (bootLoopTicks >= 2) &&
                                  (::bootPreset == 0 || currentPreset != 0 || (safeElapsedMs(now, setupDoneMs) >= 500));
        for (uint8_t s = 0; s < NUM_SIDES; s++) {
          if (sides[s].pendingApply) {
            if (sides[s].bootPendingTimer) {
              if (!wledBootDone) continue;
              if (resolvePresetId(sides[s].pendingPreset) == 0) {
                // Configured boot preset not found; fall back immediately to base preset
                sides[s].bootPendingTimer  = false;
                sides[s].eventActive       = false;
                sides[s].eventPreset[0]    = '\0';
                sides[s].eventDurationMs   = 0;
                sides[s].eventOutroMs      = 0;
                sides[s].pendingApply      = false;
                sides[s].pendingForceReset = false;
                if (sides[s].basePreset[0]) {
                  queueSidePreset(s, sides[s].basePreset, sides[s].baseColor, sides[s].baseBpm, 0, true);
                }
                continue;
              }
            }
            if (applyPresetToSegment(sides[s].pendingPreset, sides[s].pendingColor, sides[s].pendingBpm, s,
                                     sides[s].pendingTransitionMs, sides[s].pendingAllowMultiSeg,
                                     sides[s].pendingForceReset)) {
              sides[s].pendingApply      = false;
              sides[s].pendingForceReset = false;
              if (sides[s].bootPendingTimer) {
                sides[s].bootPendingTimer = false;
                sides[s].eventStartMs     = millis();
              }
            }
          }
        }
      }
    }

    void handleOverlayDraw() override {
      if (!initDone || !enabled) return;

      const bool bassActive = getEffectiveBassActive();
      const uint8_t numSegs = strip.getSegmentsNum();

      for (uint8_t s = 0; s < NUM_SIDES && s < numSegs; s++) {
        // Keep strip dark for the 1 tick while waiting for WLED bootPreset to finish before bootAnimPreset starts.
        if (sides[s].bootPendingTimer) {
          const Segment& seg = strip.getSegment(s);
          if (seg.isActive()) {
            for (uint16_t i = seg.start; i < seg.stop; i++) {
              strip.setPixelColor(i, 0);
            }
          }
          continue;
        }
        // Gate side s only when no game_event is running, io_toggle is enabled, bass is OFF,
        // and the active preset is not brightness_preview (which always ignores IO33).
        if (sides[s].eventActive || !sides[s].baseIoToggle || bassActive ||
            strcasecmp(sides[s].basePreset, "brightness_preview") == 0) continue;

        const Segment& seg = strip.getSegment(s);
        if (!seg.isActive()) continue;

        if (offScale == 0) {
          for (uint16_t i = seg.start; i < seg.stop; i++) {
            strip.setPixelColor(i, 0);
          }
        } else {
          for (uint16_t i = seg.start; i < seg.stop; i++) {
            strip.setPixelColor(i, color_fade(strip.getPixelColor(i), offScale, false));
          }
        }
      }
    }

    void addToJsonInfo(JsonObject& root) override {
      if (!enabled) return;

      JsonObject user = root["u"];
      if (user.isNull()) user = root.createNestedObject("u");

      JsonArray status = user.createNestedArray(F("ITG Subs"));
      char buf[64], srcBuf[16];
      if (simIO) {
        if (simBpm >= 30) snprintf(srcBuf, sizeof(srcBuf), "SIM:%uBPM", simBpm);
        else              snprintf(srcBuf, sizeof(srcBuf), "%s", simBass ? "SIM:ON" : "SIM:OFF");
      } else {
        snprintf(srcBuf, sizeof(srcBuf), "%s", allocatedPin < 0 ? "PIN ERR" : (hwIoActive ? "HW:ON" : "HW:OFF"));
      }

      auto fmtSide = [&](uint8_t s, char* out, size_t n) {
        if (sides[s].eventActive) {
          snprintf(out, n, "EVT(%.1fs)", getRemainingEventMs(s) / 1000.0f);
        } else {
          snprintf(out, n, "%s", sides[s].baseIoToggle ? "IO" : "HOLD");
        }
      };

      char lBuf[16], rBuf[16];
      fmtSide(0, lBuf, sizeof(lBuf));
      fmtSide(1, rBuf, sizeof(rBuf));
      snprintf(buf, sizeof(buf), "L:%s R:%s [%s]", lBuf, rBuf, srcBuf);
      status.add(buf);
    }

    void addToJsonState(JsonObject& root) override {
      if (!initDone || !enabled) return;

      JsonObject obj = root[FPSTR(_jsonKey)];
      if (obj.isNull()) obj = root.createNestedObject(FPSTR(_jsonKey));

      obj[F("bri")]       = bri;
      obj[F("io")]        = getEffectiveBassActive();
      obj[F("sim")]       = simIO;
      obj[F("bass")]      = simBass;
      obj[F("sim_bpm")]   = simBpm;
      obj[F("pin")]           = allocatedPin;
      obj[F("udp_ctrl_port")] = ITG_SUBS_CTRL_UDP_PORT;
      obj[F("udp_ctrl_pkts")] = ctrlUdpPackets;
      JsonArray calArr    = obj.createNestedArray(F("cal"));
      calArr.add(calR);
      calArr.add(calG);
      calArr.add(calB);
      obj[F("col_norm")]  = colNorm;
      obj[F("col_gamma")] = colGamma;

      const char* sideKeys[NUM_SIDES] = {"left", "right"};
      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        JsonObject so = obj.createNestedObject(sideKeys[s]);
        so[F("preset")]    = sides[s].basePreset;
        so[F("io_toggle")] = sides[s].baseIoToggle;
        if (sides[s].baseColor.count > 0) {
          JsonArray ca = so.createNestedArray(F("col"));
          for (uint8_t i = 0; i < sides[s].baseColor.count; i++) {
            uint32_t c = sides[s].baseColor.colors[i];
            JsonArray slot = ca.createNestedArray();
            slot.add(R(c));
            slot.add(G(c));
            slot.add(B(c));
            if (W(c) > 0) slot.add(W(c));
          }
        } else {
          so[F("col")] = nullptr;
        }
        if (sides[s].baseBpm.active()) {
          so[F("bpm")] = sides[s].baseBpm.bpm;
          if (sides[s].baseBpm.beats > 0.0f) {
            so[F("beats")] = sides[s].baseBpm.beats;
          } else {
            so[F("beats")] = nullptr;
          }
        } else {
          so[F("bpm")]   = nullptr;
          so[F("beats")] = nullptr;
        }
        if (sides[s].eventActive) {
          so[F("game_event")] = sides[s].eventPreset;
          so[F("rem_ms")]     = getRemainingEventMs(s);
        } else {
          so[F("game_event")] = nullptr;
          so[F("rem_ms")]     = 0;
        }
      }
    }

    void readFromJsonState(JsonObject& root) override {
      if (!initDone || !enabled) return;

      // Preserve applied preset tracking if this JSON call only adjusts brightness/power/nightlight
      // (without modifying segments, presets, or playlists).
      preserveAppliedOnStateChange = false;
      const bool touchesSegmentsOrPresets =
        !root[F("seg")].isNull() || !root[F("ps")].isNull() || !root[F("pl")].isNull() ||
        !root[F("playlist")].isNull() || !root[F("win")].isNull() || !root[F("pd")].isNull();
      if (!touchesSegmentsOrPresets &&
          (!root[F("bri")].isNull() || !root[F("on")].isNull() || !root[F("nl")].isNull())) {
        preserveAppliedOnStateChange = true;
      }

      JsonObject obj = root[FPSTR(_jsonKey)];
      if (obj.isNull()) return;

      // Optional master brightness control directly inside itg_subs (0..255, RAM-only, no animation reset)
      if (!obj[F("bri")].isNull()) {
        const uint8_t newBri = clampByte(obj[F("bri")].as<int>());
        const bool wasOn = (bri > 0);
        if (newBri == 0) {
          if (wasOn) briLast = bri;
          bri = 0;
        } else {
          bri = newBri;
          if (!wasOn) {
            for (size_t i = 0; i < strip.getSegmentsNum(); i++) {
              strip.getSegment(i).freeze = false;
            }
          }
        }
        if (!obj[F("tt")].isNull()) {
          jsonTransitionOnce = true;
          strip.setTransition(obj[F("tt")].as<uint16_t>());
        }
        applyingInternal = true;
        stateUpdated(CALL_MODE_DIRECT_CHANGE);
        applyingInternal = false;
      }

      // Live RAM-only simulation toggles (zero flash writes)
      const bool hasSimCmd    = !obj[F("sim")].isNull();
      const bool hasSimBpmCmd = !obj[F("sim_bpm")].isNull();
      const bool hasBassCmd   = !obj[F("bass")].isNull();
      const bool explicitSimCmd = hasSimCmd || hasSimBpmCmd || hasBassCmd;
      bool setPositiveSimBpm = false;

      if (hasSimCmd) {
        simIO = obj[F("sim")].as<bool>();
        if (!simIO) {
          simBass = false;
          simBpm  = 0;
#ifdef WLED_QEMU_SIM
          autoSimBpm       = false;
          manualSimBpmMode = false;
#endif
        }
      }
      if (hasSimBpmCmd) {
        int bpm = obj[F("sim_bpm")].as<int>();
        if (bpm <= 0) {
          simBpm = 0;
#ifdef WLED_QEMU_SIM
          autoSimBpm       = false;
          manualSimBpmMode = false;
#endif
        } else {
          if (bpm < 30)  bpm = 30;
          if (bpm > 300) bpm = 300;
          simBpm            = static_cast<uint16_t>(bpm);
          lastSimToggleMs   = millis();
          simBass           = true;
          setPositiveSimBpm = true;
#ifdef WLED_QEMU_SIM
          if (simIO) {
            autoSimBpm       = true;
            manualSimBpmMode = true;
          }
#endif
        }
      }
      if (hasBassCmd) {
        // Explicit manual bass bool switches out of auto-BPM oscillator mode so it won't fight live bridges
        if (!setPositiveSimBpm) {
          simBpm = 0;
#ifdef WLED_QEMU_SIM
          autoSimBpm       = false;
          manualSimBpmMode = false;
#endif
        }
        simBass = obj[F("bass")].as<bool>();
      } else if (hasSimCmd && simIO && !hasSimBpmCmd && simBpm == 0) {
#ifdef WLED_QEMU_SIM
        autoSimBpm       = false;
        manualSimBpmMode = false;
#endif
      }
#ifndef WLED_QEMU_SIM
      (void)explicitSimCmd;
#endif

      // Live RAM-only WS2814 API color calibration (zero flash writes)
      bool calChanged = false;
      if (obj[F("cal")].is<JsonArray>()) {
        JsonArray ca = obj[F("cal")].as<JsonArray>();
        if (ca.size() >= 3) {
          const uint8_t nr = clampByte(ca[0].as<int>());
          const uint8_t ng = clampByte(ca[1].as<int>());
          const uint8_t nb = clampByte(ca[2].as<int>());
          if (nr != calR || ng != calG || nb != calB) {
            calR = nr;
            calG = ng;
            calB = nb;
            calChanged = true;
          }
        }
      }
      if (!obj[F("col_norm")].isNull()) {
        const bool nn = obj[F("col_norm")].as<bool>();
        if (nn != colNorm) {
          colNorm = nn;
          calChanged = true;
        }
      }
      if (obj.containsKey(F("col_gamma"))) {
        JsonVariantConst gv = obj[F("col_gamma")];
        float ng = 0.0f;
        if (!gv.isNull() && !(gv.is<bool>() && !gv.as<bool>())) {
          const float v = gv.as<float>();
          if (isfinite(v) && v > 0.0f) {
            ng = clampFloat(v, 0.5f, 3.0f);
          }
        }
        if (fabsf(ng - colGamma) >= 0.005f) {
          colGamma = ng;
          calChanged = true;
        }
      }

      bool hasLeft  = obj[F("left")].is<JsonObject>();
      bool hasRight = obj[F("right")].is<JsonObject>();

      if (hasLeft) {
        applyCommandToSide(0, obj[F("left")].as<JsonObjectConst>(), false);
      }
      if (hasRight) {
        applyCommandToSide(1, obj[F("right")].as<JsonObjectConst>(), false);
      }
      if (!hasLeft && !hasRight) {
        applyCommandToSide(0, obj, true);
        applyCommandToSide(1, obj, true);
      }

      if (calChanged) {
        const uint16_t calTtMs = !obj[F("tt")].isNull() ? obj[F("tt")].as<uint16_t>() : 0;
        reapplyActiveColorOverrides(calTtMs);
      }

#ifdef WLED_QEMU_SIM
      if (!explicitSimCmd) {
        syncQemuAutoSimBpm(millis());
      }
#endif

      strip.trigger();
    }

    void addToConfig(JsonObject& root) override {
      // Only persistent hardware/default settings are stored in cfg.json (sim flags stay RAM-only)
      JsonObject top = root.createNestedObject(FPSTR(_name));
      top[FPSTR(_enabled)]    = enabled;
      top[F("pin")]           = ioPin;
      top[F("activeLow")]     = activeLow;
      top[F("debounceMs")]    = debounceMs;
      top[F("defaultPreset")] = defaultPreset;
      top[F("bootPreset")]    = bootAnimPreset;
      top[F("bootAnimSec")]   = bootAnimSec;
      top[F("offScale")]      = offScale;
      top[F("calR")]          = calR;
      top[F("calG")]          = calG;
      top[F("calB")]          = calB;
      top[F("colNorm")]       = colNorm;
      top[F("colGamma")]      = colGamma;
    }

    bool readFromConfig(JsonObject& root) override {
      JsonObject top = root[FPSTR(_name)];
      bool configComplete = !top.isNull();

      bool     newEnabled    = enabled;
      int8_t   newPin        = ioPin;
      bool     newActiveLow  = activeLow;
      uint16_t newDebounceMs = debounceMs;
      String   newDefPreset  = defaultPreset;
      String   newBootPreset = bootAnimPreset;
      float    newBootSec    = bootAnimSec;
      uint8_t  newOffScale   = offScale;
      uint8_t  newCalR       = calR;
      uint8_t  newCalG       = calG;
      uint8_t  newCalB       = calB;
      bool     newColNorm    = colNorm;
      float    newColGamma   = colGamma;

      configComplete &= getJsonValue(top[FPSTR(_enabled)],    newEnabled, true);
      configComplete &= getJsonValue(top[F("pin")],           newPin, 33);
      configComplete &= getJsonValue(top[F("activeLow")],     newActiveLow, true);
      configComplete &= getJsonValue(top[F("debounceMs")],    newDebounceMs, 5);
      configComplete &= getJsonValue(top[F("defaultPreset")], newDefPreset, String(F("stock_itg")));
      configComplete &= getJsonValue(top[F("bootPreset")],    newBootPreset, String(F("song_start")));
      configComplete &= getJsonValue(top[F("bootAnimSec")],   newBootSec, 3.0f);
      configComplete &= getJsonValue(top[F("offScale")],      newOffScale, 0);
      configComplete &= getJsonValue(top[F("calR")],          newCalR, DEFAULT_CAL_R);
      configComplete &= getJsonValue(top[F("calG")],          newCalG, DEFAULT_CAL_G);
      configComplete &= getJsonValue(top[F("calB")],          newCalB, DEFAULT_CAL_B);
      configComplete &= getJsonValue(top[F("colNorm")],       newColNorm, true);
      configComplete &= getJsonValue(top[F("colGamma")],      newColGamma, 2.0f);

      if (!isfinite(newBootSec) || newBootSec <= 0.0f) {
        newBootSec = 0.0f;
      } else {
        newBootSec = clampFloat(newBootSec, 0.5f, 15.0f);
      }

      if (!isfinite(newColGamma) || newColGamma <= 0.0f) {
        newColGamma = 0.0f;
      } else {
        newColGamma = clampFloat(newColGamma, 0.5f, 3.0f);
      }

      const bool pinChanged = (newPin != ioPin) || (newEnabled != enabled);
      const bool calChanged = (newCalR != calR) || (newCalG != calG) || (newCalB != calB) ||
                              (newColNorm != colNorm) || (fabsf(newColGamma - colGamma) >= 0.005f);

      enabled       = newEnabled;
      ioPin         = newPin;
      activeLow     = newActiveLow;
      debounceMs    = newDebounceMs;
      defaultPreset  = newDefPreset;
      bootAnimPreset = newBootPreset;
      bootAnimSec    = newBootSec;
      offScale      = newOffScale;
      calR          = newCalR;
      calG          = newCalG;
      calB          = newCalB;
      colNorm       = newColNorm;
      colGamma      = newColGamma;

      if (initDone && pinChanged) {
        configurePin();
      }
      if (initDone && calChanged) {
        reapplyActiveColorOverrides(0);
      }
      if (initDone) {
        strip.trigger();
      }

      return configComplete;
    }

    void appendConfigData() override {
      oappend(F("addInfo('ITGSubs:pin',1,'<i>PC817 OUT GPIO (33 or 25 on GL-C-016WL-D)</i>');"));
      oappend(F("addInfo('ITGSubs:activeLow',1,'<i>Checked for PC817 (OUT pulls to GND when 12V is ON)</i>');"));
      oappend(F("addInfo('ITGSubs:debounceMs',1,'<i>Glitch filter in ms (5ms recommended)</i>');"));
      oappend(F("addInfo('ITGSubs:defaultPreset',1,'<i>Boot default preset name or ID (e.g. stock_itg)</i>');"));
      oappend(F("addInfo('ITGSubs:bootPreset',1,'<i>Power-on animation preset name or ID (e.g. song_start; blank to disable)</i>');"));
      oappend(F("addInfo('ITGSubs:bootAnimSec',1,'<i>Power-on animation duration in seconds (default 3.0; 0 to disable)</i>');"));
      oappend(F("addInfo('ITGSubs:offScale',1,'<i>0 = blackout when OFF, 1-254 = dim glow</i>');"));
      oappend(F("addInfo('ITGSubs:calR',1,'<i>API col Red gain 0-255 (default 255; live preview on edit, Save to persist)</i>');"));
      oappend(F("addInfo('ITGSubs:calG',1,'<i>API col Green gain 0-255 (WS2814 default 145; lowers green tint on yellow/gold)</i>');"));
      oappend(F("addInfo('ITGSubs:calB',1,'<i>API col Blue gain 0-255 (WS2814 default 200; keeps purple from shifting blue)</i>');"));
      oappend(F("addInfo('ITGSubs:colNorm',1,'<i>Normalize primary RGB API col peak to 255 (brightens dim purples)</i>');"));
      oappend(F("addInfo('ITGSubs:colGamma',1,'<i>Target color gamma for API col (default 2.0, 0 = off; un-crushes indigo/orange under WLED gamma 2.8)</i>');"));
      // Live RAM-only preview when editing API color calibration fields (zero flash wear until Save)
      oappend(F(
        "(function(){"
        "function q(n){return d.querySelector('input[name=\"ITGSubs:'+n+'\"]:not([type=hidden])');}"
        "var r=q('calR'),g=q('calG'),b=q('calB'),nm=q('colNorm'),gm=q('colGamma'),ct;"
        "if(!r||!g||!b||!nm||!gm)return;"
        "function cb(v){v=parseInt(v,10);return isNaN(v)?255:(v<0?0:(v>255?255:v));}"
        "function cg(v){v=parseFloat(v);return (isNaN(v)||v<=0)?0:(v<0.5?0.5:(v>3?3:v));}"
        "function sendCal(){fetch(getURL('/json/state'),{method:'POST',headers:{'Content-Type':'application/json'},"
        "body:JSON.stringify({itg_subs:{cal:[cb(r.value),cb(g.value),cb(b.value)],col_norm:!!nm.checked,col_gamma:cg(gm.value),tt:100}})});}"
        "function schedCal(){clearTimeout(ct);ct=setTimeout(sendCal,80);}"
        "[r,g,b,gm].forEach(function(x){x.addEventListener('input',schedCal);x.addEventListener('change',sendCal);});"
        "nm.addEventListener('change',sendCal);"
        "})();"
      ));
      // Inject live RAM-only IO33 Simulation + Manual/BPM controls (no Save click / zero flash wear)
      oappend(F(
        "(function(){"
        "var el=d.querySelector('input[name=\"ITGSubs:colGamma\"]:not([type=hidden])')||d.querySelector('input[name=\"ITGSubs:offScale\"]:not([type=hidden])');if(!el)return;"
        "var box=d.createElement('div');box.style.marginTop='8px';"
        "box.innerHTML='<hr class=sml><b>Live Bench Test (RAM only, resets on reboot):</b><br>"
        "IO33 Simulation <input type=checkbox id=itgSim><br>"
        "<div id=itgSimOpt style=\"display:none;margin-top:4px\">"
        "Mode <select id=itgMode><option value=0>Manual (On/Off)</option><option value=1>BPM Cycle</option></select><br>"
        "<span id=itgBassRow>Bass Signal <input type=checkbox id=itgBass></span>"
        "<span id=itgBpmRow style=\"display:none\">BPM <input type=range id=itgBpmR min=30 max=240 value=140 style=\"width:130px;vertical-align:middle\"> "
        "<input type=number id=itgBpmN min=30 max=240 value=140 style=\"width:58px\"></span></div>';"
        "el.parentNode.appendChild(box);"
        "var s=gId('itgSim'),opt=gId('itgSimOpt'),m=gId('itgMode'),b=gId('itgBass'),br=gId('itgBassRow'),pr=gId('itgBpmRow'),rng=gId('itgBpmR'),num=gId('itgBpmN'),tmr;"
        "function clamp(v){v=parseInt(v,10)||140;return v<30?30:(v>240?240:v);}"
        "function upd(){opt.style.display=s.checked?'block':'none';var isBpm=(m.value==='1');br.style.display=isBpm?'none':'inline';pr.style.display=isBpm?'inline':'none';}"
        "function push(){upd();var isBpm=s.checked&&m.value==='1';var p={sim:s.checked,sim_bpm:isBpm?clamp(num.value):0};if(!isBpm)p.bass=s.checked&&b.checked;"
        "fetch(getURL('/json/state'),{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({itg_subs:p})});}"
        "function sched(){clearTimeout(tmr);tmr=setTimeout(push,80);}"
        "s.onchange=function(){if(!s.checked){b.checked=false;m.value='0';}push();};"
        "m.onchange=push;b.onchange=push;"
        "rng.oninput=function(){num.value=rng.value;sched();};"
        "num.onchange=function(){var v=clamp(num.value);num.value=v;rng.value=v;push();};"
        "fetch(getURL('/json/state')).then(x=>x.json()).then(j=>{"
        "var it=j&&j.itg_subs;if(!it)return;s.checked=!!it.sim;b.checked=!!it.bass;"
        "if(it.sim_bpm>=30){m.value='1';rng.value=it.sim_bpm;num.value=it.sim_bpm;}else{m.value='0';}upd();});"
        "})();"
      ));
    }

    void onStateChange(uint8_t mode) override {
      // If WLED state was changed externally (e.g., manual UI edit), invalidate per-side preset tracking.
      // Brightness/power-only changes preserve tracking so animations do not restart.
      if (!initDone || applyingInternal) return;
      if (preserveAppliedOnStateChange) {
        preserveAppliedOnStateChange = false;
        return;
      }
      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        sides[s].appliedPresetId        = 0;
        sides[s].appliedPresetPal       = 0;
        sides[s].appliedPresetFx        = 0;
        sides[s].appliedPresetSpeed     = DEFAULT_SPEED;
        sides[s].appliedPresetIntensity = DEFAULT_INTENSITY;
        sides[s].appliedPresetCheck1    = false;
        sides[s].appliedColor.clear();
        sides[s].appliedBpm.clear();
        s_bossRt[s].bpm = 0.0f;
      }
    }

    uint16_t getId() override {
      return USERMOD_ID_UNSPECIFIED;
    }
};

const char ITGSubsUsermod::_name[]    PROGMEM = "ITGSubs";
const char ITGSubsUsermod::_jsonKey[] PROGMEM = "itg_subs";
const char ITGSubsUsermod::_enabled[] PROGMEM = "enabled";

static ITGSubsUsermod itg_subs_usermod;
REGISTER_USERMOD(itg_subs_usermod);
