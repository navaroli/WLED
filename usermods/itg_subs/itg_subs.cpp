#include "wled.h"
#include <math.h>
#include <vector>

struct BossCheckerRuntime {
  float         bpm       = 0.0f;   // 0 = use preset sx; else 30.0..300.0
  float         beats     = 4.0f;   // beats per checkerboard swap (default 4.0)
  float         phaseFrac = 0.0f;   // [0.0, 1.0) continuous progress within current swap
  unsigned long lastNow   = 0;      // last strip.now observed
  bool          stepOdd   = false;  // current checkerboard parity
};

static BossCheckerRuntime s_bossRt[2];  // 0 = left (Seg 0), 1 = right (Seg 1)
static uint8_t s_ringFillFxId    = 255;
static uint8_t s_bossCheckerFxId = 255;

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

      // Pending preset load queue (independent per side)
      bool          pendingApply         = false;
      char          pendingPreset[NAME_LEN] = "";
      ColorOverride pendingColor;
      BpmOverride   pendingBpm;
      uint16_t      pendingTransitionMs  = 0;
      bool          pendingAllowMultiSeg = false;

      // Currently applied preset metadata & overrides on this side (0 = unknown / externally modified)
      uint8_t       appliedPresetId        = 0;
      uint8_t       appliedPresetPal       = 0;
      uint8_t       appliedPresetFx        = 0;
      uint8_t       appliedPresetSpeed     = DEFAULT_SPEED;
      uint8_t       appliedPresetIntensity = DEFAULT_INTENSITY;
      bool          appliedPresetCheck1    = false;
      ColorOverride appliedColor;
      BpmOverride   appliedBpm;

#ifdef WLED_QEMU_SIM
      // Effective gameplay BPM tracked for QEMU automatic IO33 simulation
      // (captures song_start's bpm even when next_preset is stock_itg without next_bpm)
      float         qemuGameplayBpm        = 0.0f;
      float         nextQemuGameplayBpm    = 0.0f;
#endif
    };

    // Persistent config (saved in cfg.json via Config -> Usermods -> ITGSubs)
    bool     enabled       = true;
    int8_t   ioPin         = 33;          // GL-C-016WL-D extended header IO33
    bool     activeLow     = true;        // PC817 pulls OUT -> GND (LOW) when 12V is ON
    uint16_t debounceMs    = 5;           // Short EMI glitch filter
    String   defaultPreset = "stock_itg"; // Boot default preset name or ID
    uint8_t  offScale      = 0;           // 0 = blackout when IO is OFF; 1..254 = dim glow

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
#ifdef WLED_QEMU_SIM
    bool          autoSimBpm                   = false;  // true when simIO/simBpm was auto-enabled by gameplay BPM
#endif
    bool          applyingInternal             = false;
    bool          preserveAppliedOnStateChange = false;
    bool          effectRegistered             = false;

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

    // Derive a deep dark shadow shade (~10% brightness) from a primary color so single-RGB
    // palette presets (like music_select) render ~50% bright / ~50% dark via pal=3 (* Colors 1&2).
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

      // Deep shadow shade (-12/256 ≈ -17° hue, rich saturation, ~10% brightness)
      uint16_t s2 = static_cast<uint16_t>(hsv.s) + 25U;
      if (s2 > 255U) s2 = 255U;
      uint8_t v2 = static_cast<uint8_t>((static_cast<uint16_t>(hsv.v) * 26U) / 255U);
      if (v2 < 8 && hsv.v > 0) v2 = 8;
      CHSV h2(static_cast<uint8_t>(hsv.h - 12), static_cast<uint8_t>(s2), v2);
      CRGB rgb2;
      hsv2rgb_spectrum(h2, rgb2);
      return RGBW32(rgb2.r, rgb2.g, rgb2.b, 0);
    }

    // Resolve final segment color slots, write-mask, and palette ID for a non-empty ColorOverride.
    static void resolveColorAndPalette(uint8_t basePal, const ColorOverride& ov,
                                       uint32_t outColors[3], uint8_t& outMask, uint8_t& outPal) {
      outColors[0] = outColors[1] = outColors[2] = 0;
      outMask = 0;
      outPal  = basePal;
      if (ov.count == 0) return;

      const bool isPaletteDriven = (basePal >= 2);  // 2..5 color palettes or >=6 fixed/custom palettes
      if (isPaletteDriven) {
        if (ov.count == 1) {
          if (basePal == 2) {
            outColors[0] = ov.colors[0];
            outMask = 0x01;
            outPal  = 2;  // * Color 1
          } else {
            // * Colors 1&2 -> CRGBPalette16(prim, prim, dark, dark): ~50% bright / ~50% dark
            outColors[0] = ov.colors[0];
            outColors[1] = deriveDarkShadow(ov.colors[0]);
            outMask = 0x03;
            outPal  = 3;  // * Colors 1&2
          }
        } else if (ov.count == 2) {
          outColors[0] = ov.colors[0];
          outColors[1] = ov.colors[1];
          outMask = 0x03;
          outPal  = 3;    // * Colors 1&2
        } else {
          outColors[0] = ov.colors[0];
          outColors[1] = ov.colors[1];
          outColors[2] = ov.colors[2];
          outMask = 0x07;
          outPal  = 4;    // * Color Gradient
        }
      } else {
        // Default palette (0) / direct-color effects: only replace explicitly supplied slots
        for (uint8_t i = 0; i < ov.count && i < 3; i++) {
          outColors[i] = ov.colors[i];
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
      if (fx == FX_MODE_STATIC || fx == s_ringFillFxId || fx == s_bossCheckerFxId) return false;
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

    uint32_t getRemainingEventMs(uint8_t s) const {
      if (s >= NUM_SIDES || !sides[s].eventActive || sides[s].eventDurationMs == 0) return 0;
      unsigned long elapsed = millis() - sides[s].eventStartMs;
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
                              uint8_t targetSeg, uint16_t transitionMs, bool allowMultiSeg) {
      if (targetSeg >= strip.getSegmentsNum()) return true;

      uint8_t presetId = resolvePresetId(nameOrId);
      if (presetId == 0) {
        DEBUG_PRINTF_P(PSTR("[itg_subs] Preset not found: %s\n"), nameOrId ? nameOrId : "(null)");
        return true;
      }

      if (targetSeg < NUM_SIDES && sides[targetSeg].appliedPresetId == presetId) {
        const bool colorSame = (sides[targetSeg].appliedColor == colorOv);
        const bool bpmSame   = (sides[targetSeg].appliedBpm == bpmOv);

        // Already running this exact preset, color, & BPM override -> no-op (no restart, no FS read)
        if (colorSame && bpmSame) {
          return true;
        }

        // Fast path: same preset, color unchanged or can crossfade in place, and/or BPM changed ->
        // update in place without markForReset() or flash reload.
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
            resolveColorAndPalette(basePal, colorOv, outColors, outMask, outPal);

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
              setBossRuntime(targetSeg, bpmOv, false);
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

          stateUpdated(CALL_MODE_NO_NOTIFY);
          applyingInternal = false;
          sides[targetSeg].appliedColor = colorOv;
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
            resolveColorAndPalette(presetPal, colorOv, outColors, outMask, outPal);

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
                         const BpmOverride& bpmOv, uint16_t transitionMs, bool allowMultiSeg) {
      if (s >= NUM_SIDES || !presetName || !presetName[0]) return;
      strlcpy(sides[s].pendingPreset, presetName, NAME_LEN);
      sides[s].pendingColor         = colorOv;
      sides[s].pendingBpm           = bpmOv;
      sides[s].pendingTransitionMs  = transitionMs;
      sides[s].pendingAllowMultiSeg = allowMultiSeg;
      sides[s].pendingApply         = true;
    }

    void applyCommandToSide(uint8_t s, JsonObjectConst cmd, bool allowMultiSeg) {
      if (s >= NUM_SIDES || cmd.isNull()) return;

      uint16_t ttInMs = !cmd[F("tt_in")].isNull() ? cmd[F("tt_in")].as<uint16_t>() : (cmd[F("tt")] | 0);

      // 1) Timed game_event (requires positive "sec" duration; preserves underlying base state)
      if (!cmd[F("game_event")].isNull()) {
        float sec = cmd[F("sec")] | 0.0f;
        if (sec <= 0.0f) return;  // Guard: game_event requires a positive duration

        char evtBuf[NAME_LEN];
        copyPresetValue(cmd[F("game_event")], evtBuf, sizeof(evtBuf));
        if (!evtBuf[0]) return;

        SideState& st = sides[s];
        st.eventActive     = true;
        strlcpy(st.eventPreset, evtBuf, NAME_LEN);
        st.eventColor.clear();
        if (cmd.containsKey(F("col"))) {
          parseColorOverride(cmd[F("col")], st.eventColor);
        }
        parseBpmFields(cmd, F("bpm"), F("beats"), st.eventBpm, true);
        st.eventStartMs    = millis();
        st.eventDurationMs = static_cast<uint32_t>(sec * 1000.0f);
        st.eventOutroMs    = cmd[F("tt_out")] | 0;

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
          st.nextQemuGameplayBpm = st.nextBpm.active() ? st.nextBpm.bpm
                                                       : (st.eventBpm.active() ? st.eventBpm.bpm : 0.0f);
        } else {
          st.nextQemuGameplayBpm = 0.0f;
        }
#endif

        queueSidePreset(s, st.eventPreset, st.eventColor, st.eventBpm, ttInMs, allowMultiSeg);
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
      st.eventActive     = false;
      st.eventPreset[0]  = '\0';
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

#ifdef WLED_QEMU_SIM
    void syncQemuAutoSimBpm(unsigned long now) {
      // Never override an active manual simIO session explicitly toggled by the user
      if (simIO && !autoSimBpm) return;

      float activeBpm   = 0.0f;
      bool  anyIoToggle = false;
      bool  anyEvent    = false;

      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        const SideState& st = sides[s];
        if (st.eventActive) {
          anyEvent = true;
          continue;
        }
        if (st.baseIoToggle) {
          anyIoToggle = true;
          const float b = st.baseBpm.active() ? st.baseBpm.bpm : st.qemuGameplayBpm;
          if (b > activeBpm) activeBpm = b;
        }
      }

      if (activeBpm > 0.0f) {
        int clamped = static_cast<int>(lroundf(activeBpm));
        if (clamped < 30)  clamped = 30;
        if (clamped > 300) clamped = 300;
        const uint16_t targetBpm = static_cast<uint16_t>(clamped);
        if (!simIO || simBpm != targetBpm) {
          simIO           = true;
          autoSimBpm      = true;
          simBpm          = targetBpm;
          simBass         = true;
          lastSimToggleMs = now;
          strip.trigger();
        }
      } else if (autoSimBpm && !anyEvent) {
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
        s_ringFillFxId    = strip.addEffect(255, &mode_itg_ring_fill, _data_FX_MODE_ITG_RING_FILL);
        s_bossCheckerFxId = strip.addEffect(255, &mode_itg_boss_checker, _data_FX_MODE_ITG_BOSS_CHECKER);
        effectRegistered = true;
      }

      // Safe boot defaults: hardware IO33 mode (simulation OFF), stock_itg + io_toggle=true
      simIO                        = false;
      simBass                      = false;
      simBpm                       = 0;
      lastSimToggleMs              = 0;
#ifdef WLED_QEMU_SIM
      autoSimBpm                   = false;
#endif
      preserveAppliedOnStateChange = false;
      configurePin();

      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        strlcpy(sides[s].basePreset, defaultPreset.c_str(), NAME_LEN);
        sides[s].baseIoToggle = true;
        sides[s].baseColor.clear();
        sides[s].baseBpm.clear();
        sides[s].eventActive  = false;
        sides[s].eventColor.clear();
        sides[s].eventBpm.clear();
        sides[s].nextColor.clear();
        sides[s].nextBpm.clear();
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
        if (enabled && sides[s].basePreset[0]) {
          queueSidePreset(s, sides[s].basePreset, sides[s].baseColor, sides[s].baseBpm, 0, true);
        }
      }

      initDone = true;
      strip.trigger();
    }

    void loop() override {
      if (!initDone || !enabled) return;

      preserveAppliedOnStateChange = false;
      const unsigned long now = millis();

      // Keep preset name->ID cache synchronized with WLED UI edits (read-only)
      if (!cacheLoaded || presetsModifiedTime != cachedPresetsModTime) {
        if (now - lastCacheRetryMs >= 250) {
          lastCacheRetryMs = now;
          refreshPresetCache();
        }
      }

      // Poll hardware IO33 or drive drift-free BPM simulation oscillator (50% duty cycle at simBpm)
      if (simIO) {
        if (simBpm >= 30) {
          const uint64_t halfBeats = (static_cast<uint64_t>(now - lastSimToggleMs) * static_cast<uint64_t>(simBpm)) / 30000ULL;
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
        if (rawHwState != hwIoActive && (now - lastRawChangeMs >= debounceMs)) {
          hwIoActive = rawHwState;
          strip.trigger();
        }
      }

      // Check per-side timed game_event expirations
      bool anyEventExpired = false;
      for (uint8_t s = 0; s < NUM_SIDES; s++) {
        SideState& st = sides[s];
        if (st.eventActive && st.eventDurationMs > 0 && (now - st.eventStartMs >= st.eventDurationMs)) {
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
        syncQemuAutoSimBpm(now);
      }
#else
      (void)anyEventExpired;
#endif

      // Apply pending remapped presets (only once preset cache is loaded so names resolve)
      if (cacheLoaded) {
        for (uint8_t s = 0; s < NUM_SIDES; s++) {
          if (sides[s].pendingApply) {
            if (applyPresetToSegment(sides[s].pendingPreset, sides[s].pendingColor, sides[s].pendingBpm, s,
                                     sides[s].pendingTransitionMs, sides[s].pendingAllowMultiSeg)) {
              sides[s].pendingApply = false;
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

      obj[F("bri")]     = bri;
      obj[F("io")]      = getEffectiveBassActive();
      obj[F("sim")]     = simIO;
      obj[F("bass")]    = simBass;
      obj[F("sim_bpm")] = simBpm;
      obj[F("pin")]     = allocatedPin;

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
      const bool explicitSimCmd = !obj[F("sim")].isNull() || !obj[F("sim_bpm")].isNull() || !obj[F("bass")].isNull();
#ifdef WLED_QEMU_SIM
      if (explicitSimCmd) {
        autoSimBpm = false;
      }
#else
      (void)explicitSimCmd;
#endif
      if (!obj[F("sim")].isNull()) {
        simIO = obj[F("sim")].as<bool>();
        if (!simIO) {
          simBass = false;
          simBpm  = 0;
        }
      }
      if (!obj[F("sim_bpm")].isNull()) {
        int bpm = obj[F("sim_bpm")].as<int>();
        if (bpm <= 0) {
          simBpm = 0;
        } else {
          if (bpm < 30)  bpm = 30;
          if (bpm > 300) bpm = 300;
          simBpm          = static_cast<uint16_t>(bpm);
          lastSimToggleMs = millis();
          simBass         = true;
        }
      }
      if (!obj[F("bass")].isNull()) {
        simBass = obj[F("bass")].as<bool>();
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
      top[F("offScale")]      = offScale;
    }

    bool readFromConfig(JsonObject& root) override {
      JsonObject top = root[FPSTR(_name)];
      bool configComplete = !top.isNull();

      bool     newEnabled    = enabled;
      int8_t   newPin        = ioPin;
      bool     newActiveLow  = activeLow;
      uint16_t newDebounceMs = debounceMs;
      String   newDefPreset  = defaultPreset;
      uint8_t  newOffScale   = offScale;

      configComplete &= getJsonValue(top[FPSTR(_enabled)],    newEnabled, true);
      configComplete &= getJsonValue(top[F("pin")],           newPin, 33);
      configComplete &= getJsonValue(top[F("activeLow")],     newActiveLow, true);
      configComplete &= getJsonValue(top[F("debounceMs")],    newDebounceMs, 5);
      configComplete &= getJsonValue(top[F("defaultPreset")], newDefPreset, String(F("stock_itg")));
      configComplete &= getJsonValue(top[F("offScale")],      newOffScale, 0);

      bool pinChanged = (newPin != ioPin) || (newEnabled != enabled);
      enabled       = newEnabled;
      ioPin         = newPin;
      activeLow     = newActiveLow;
      debounceMs    = newDebounceMs;
      defaultPreset = newDefPreset;
      offScale      = newOffScale;

      if (initDone && pinChanged) {
        configurePin();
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
      oappend(F("addInfo('ITGSubs:offScale',1,'<i>0 = blackout when OFF, 1-254 = dim glow</i>');"));
      // Inject live RAM-only IO33 Simulation + Manual/BPM controls (no Save click / zero flash wear)
      oappend(F(
        "(function(){"
        "var el=d.querySelector('input[name=\"ITGSubs:offScale\"]:not([type=hidden])');if(!el)return;"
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
