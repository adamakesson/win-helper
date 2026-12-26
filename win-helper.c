// Win-Helper: three-finger drag, keyboard shortcuts, Ctrl/Alt-click and other tweaks for Windows.
//
// No settings UI: all preferences are the constants below; edit and rebuild.
// A tray icon (three dots) has a Quit item.
// Before use, in Windows Settings > Bluetooth & devices > Touchpad:
//   - Three-finger gestures: Swipes = Nothing, Taps = Nothing
//   - Turn off "Tap twice and drag to multi-select"
// To stop it: tray icon > Quit (or taskkill /im win-helper.exe)
// Installing: run win-helper.exe from anywhere (e.g. Downloads). After one UAC prompt it copies
// itself to C:\Program Files\Win-Helper, registers the startup task for that copy and starts
// it. Running a newer win-helper.exe the same way updates it: the running copy is closed and
// replaced. It also keeps a "Win-Helper" Start menu shortcut.
// Start with Windows as administrator: on first run (one UAC prompt) it registers a
// scheduled task "Win-Helper" that starts it elevated at logon. Whenever it is
// started without admin rights while that task exists, it starts the task instead, so
// there is never another prompt. Turn it on/off from the tray menu.
//
// How the drag is computed:
//   - The cursor follows whichever finger moved the most since the previous touchpad
//     report, like ThreeFingerDragOnWindows.
//   - Fingers are paired between reports by position, not by the touchpad's contact IDs.
//   - When a finger lands or lifts, movement is ignored for SETTLE_MS: many touchpads
//     report fingers side by side as one blob and then split it, which would otherwise
//     look like a huge, instant movement.
//   - Some touchpads briefly report several times the real movement for all fingers
//     (seen when three fingers start moving sideways, often right as they land). A real
//     hand can't change speed that abruptly, so a report that moves over SPIKE_MM more
//     than the current speed predicts, and over SPIKE_RATIO times as far, is held back for up to SPIKE_HOLD_MS: if it snaps back it was an artefact and is
//     discarded; if it persists it is applied in full. Fingers that just landed are
//     taken to be at rest, so a glitch in the very first reports is caught too.
//   - Movement is timed with the touchpad's own scan timestamps, not message arrival.
//   - The cursor position is kept as a float and never re-read mid-drag, so there is
//     no race with Windows' own input queue.
//
// Keyboard and mouse remaps (replace an AutoHotkey script; see "remaps" below):
//   Left Win acts as Ctrl. Ctrl+D / Ctrl+Backspace = Delete. Ctrl+2/3/4/7/8/9/0 and
//   Ctrl+< / Ctrl+´ = the AltGr symbol on that key. Ctrl+H = Win+M. Ctrl+I = Ctrl+Shift+C.
//   Ctrl+Shift+7 = Alt+Shift+A. Left Alt+W = the Windows key, held while W is held
//   (alone: Start; with other keys: Windows-key shortcuts).
//   Alt+click = plain right-click, and a three-finger drag started with Alt held is a
//   right-button drag.
//
// Settings file: %APPDATA%\Win-Helper\settings.yaml (tray menu > Edit settings), created
// with the defaults, picked up as soon as it is saved:
//   "runAtStartup": true                start Win-Helper when you log in
//   "checkForUpdatesOnStart": true      shortly after starting, check GitHub for a newer
//                                       version and offer it in a notification
//
// Pointer speed is learned, not configured: while you use one finger normally, the app
// compares how far (and how fast) your finger moved with how far Windows moved the
// cursor, and builds Windows' speed curve from that. The drag then uses that curve, so
// it matches your touchpad settings. The curve is saved in
// %APPDATA%\Win-Helper\speed-curve.txt and relearned if pointer settings change.

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#include <windows.h>
#include <winternl.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <winhttp.h>
#include <shlobj.h>
#include <objbase.h>
#include <hidusage.h>
#include <hidpi.h>
#include <hidsdi.h>
#include <setupapi.h>
#include <dbt.h>
#include <bluetoothapis.h>
#include <winstring.h>
#include <propsys.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <wlanapi.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "version.h"

// ---------------------------------------------------------------- preferences

#define DRAG_FINGERS              3      // fingers that start a drag
static bool gThreeFingerDrag = true;      // settings.yaml: touchpadThreeFingerDrag
static volatile bool gWinAsCtrl = true;   // settings.yaml: keyboardWindowsKeysAsCtrl
static volatile bool gAltClick = true;    // settings.yaml: keyboardAltLeftClickAsRightClick
#define START_THRESHOLD_MM        1.0    // group movement before the button goes down
#define RELEASE_DELAY_MS          450    // grace period to lift and re-place fingers
#define CANCEL_MOVE_PX            2      // cursor movement during the grace period that drops immediately
// Speed curve used only until enough has been learned:
#define MIN_GAIN_PX_PER_MM        7.0    // cursor speed when moving slowly
#define MAX_GAIN_PX_PER_MM        22.0   // cursor speed when moving fast
#define ACCEL_LOW_MM_PER_S        20.0   // below this speed: MIN_GAIN
#define ACCEL_HIGH_MM_PER_S       260.0  // above this speed: MAX_GAIN
#define SETTLE_MS                 30.0   // ignore movement this long after a finger lands or lifts
#define SPIKE_HOLD_MS             80.0   // how long a sudden jump is held back before it is trusted
#define SPIKE_MM                  2.0    // a jump: this much more movement in one report than predicted...
#define SPIKE_RATIO               2.0    // ...and over this many times the predicted movement
#define USE_PALM_REJECTION        true   // ignore contacts the touchpad marks as not confident
#define FALLBACK_PAD_WIDTH_MM     105.0  // used only if the touchpad reports no physical size
#define FALLBACK_PAD_HEIGHT_MM    68.0

// ---------------------------------------------------------------- HID usages

#define PAGE_GENERIC        0x01
#define PAGE_DIGITIZER      0x0D
#define USAGE_X             0x30
#define USAGE_Y             0x31
#define USAGE_TOUCHPAD      0x05
#define USAGE_TIP_SWITCH    0x42
#define USAGE_CONFIDENCE    0x47
#define USAGE_CONTACT_ID    0x51
#define USAGE_CONTACT_COUNT 0x54
#define USAGE_SCAN_TIME     0x56

#define MAX_CONTACTS 10
#define MAX_DEVICES  8
#define TIMER_RELEASE 1
#define TIMER_TRAY_RETRY 2
#define WM_TRAY (WM_APP + 1)
#define WM_CANCEL_DRAG (WM_APP + 2)
#define TIMER_SAVE 3
#define TIMER_SETTINGS 4
#define TIMER_STEAM_ECO 7
#define TIMER_STEAM_WINDOWS 8
#define TIMER_BACKLIGHT 9
#define TIMER_GAMEPADS 10
#define TIMER_APPBAR 11
#define TIMER_GHELPER_UP 12
#define TIMER_STEAM_WIN 21    // looking at Steam's window after it was shown or maximized
#define TIMER_WIFI 20         // every 5 seconds: is the WiFi card there, and connected?
#define TIMER_TP_CHECK 18     // check Windows' touchpad settings (three-finger drag turned on)
#define TIMER_TP_VERIFY 19    // read them back after changing them
#define TIMER_MENU_TIP 17     // a tray menu item has been hovered long enough for its tooltip
#define TIMER_PAD_SOON 16     // a few quick gamepad checks after devices change
#define TIMER_PAD_BATTERY 15  // while a wireless gamepad is connected: its battery, once a minute
#define TIMER_GAME_FRONT 14  // while a Steam game runs: is its window in front (gamepad backlight)
#define TIMER_UPDATE_CHECK 5
#define UPDATE_CHECK_DELAY_MS 30000  // after starting: give the network time to come up after login
#define TASK_NAME L"Win-Helper"
#define ID_QUIT 100
#define WM_HOOK_LIFT (WM_APP + 3)
#define INPUT_MAGIC 0x54464421  // dwExtraInfo on everything we inject, so our hooks ignore it
#define ID_RELEARN 101
#define ID_STARTUP 102
#define ID_ADMIN 106
#define ID_DEBUG 103
#define ID_EDIT_REMAPS 104
#define ID_EDIT_MODES 109
#define ID_UPDATE 105
#define ID_AUTOUPDATE 107
#define ID_ABOUT 108
#define ID_DRAG 120      // the setting toggles
#define ID_WINCTRL 122
#define ID_VIDEO 123
#define ID_GAMEPAD 124
#define ID_PLEXAUDIO 125
#define ID_PLEXSCAN 126
#define ID_STEAM 127
#define ID_PLEXICON 129
#define ID_STEAM_GPU 130
#define ID_STEAM_LEARN 131
#define ID_ALTCLICK 132
#define ID_PLEXDARK 133
#define ID_TRAY_AUDIO 134
#define ID_TRAY_PAD 135
#define ID_TP_OPEN 137
#define ID_WIFI 138
#define ID_STEAM_WIN 139
#define ID_CMF_FIRST 150
#define ID_CMF_ANC 150   // noise cancellation
#define ID_CMF_LAG 155
#define ID_CMF_GAMELAG 156
#define ID_CMF_LAST 157
#define UNINSTALL_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Win-Helper"
#define WM_UPDATE_RESULT (WM_APP + 5)
#define WM_DEBUG_ESCAPE (WM_APP + 6)
#define WM_APPBAR_NOTIFY (WM_APP + 8)  // Explorer: a fullscreen app opened or closed
#define WM_VIDEO_PLAYING (WM_APP + 9)  // from the media session thread: wParam playing, lParam the window
#define WM_SEND_COMBO (WM_APP + 7)
#define WM_CMF_CHANGED (WM_APP + 11)  // from the CMF Buds thread: their state changed
#define WM_AUDIO_TRAY (WM_APP + 12)   // the audio device icon was clicked
#define WM_PAD_TRAY (WM_APP + 14)     // the gamepad icon was clicked
#define WM_TP_ANSWER (WM_APP + 15)    // the touchpad settings question was answered: wParam the button
#define WM_WATCH_UPDATE (WM_APP + 10)  // update the window notifications (not from inside one of them)  // to the remap thread: wParam key, lParam KM_* modifiers
#define UPDATE_API L"https://api.github.com/repos/adamakesson/win-helper/releases/latest"

// speed-curve learning
#define LEARN_BINS          16
#define LEARN_MIN_SPEED     4.0     // mm/s, lowest bin
#define LEARN_MAX_SPEED     600.0   // mm/s, highest bin
#define LEARN_WINDOW_MS     50.0    // measure finger vs cursor over windows this long
#define LEARN_BIN_CAP_MM    400.0   // older data fades once a bin has seen this much movement
#define LEARN_BIN_READY_MM  25.0    // movement a bin needs before it is trusted
#define SPEED_SMOOTH_MS     25.0    // smoothing of finger speed while dragging
#define SAVE_INTERVAL_MS    30000

// Debug log: off unless switched on from the tray menu; then lines are collected in
// memory and saved to the desktop on "Finish debug mode". Costs one check while off.
static volatile bool gDebugOn;
static void debugLog(const char *fmt, ...);
#define LOG(...) do { if (gDebugOn) debugLog(__VA_ARGS__); } while (0)
static void debugStart(void);
static void debugFinish(void);
static void listEdit(bool remaps);
static void swStart(void);
static bool gSwOn = true;  // settings.yaml: steamFixOversizedWindow
// GUID_CONSOLE_DISPLAY_STATE: the screen on (1), off (0) or dimmed (2)
static const GUID kConsoleDisplayState = { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };
static bool isElevated(void);
static void setInstallDeclined(bool declined);
static void applyStartup(void);
static void settingsLoad(bool userEdit);
static void settingsWrite(void);
static void settingsSetBool(const char *name, bool value);
static void quit(void);
static void videoEvaluate(void);
static void gamepadBacklightEvaluate(void);
static void videoQuit(void);
static void updateCheck(bool silent);
static void updateSignal(bool start);
static void updateInstallPending(void);
static char gPendingTag[32];               // a newer version, found and downloaded by the automatic check
static wchar_t gPendingFile[MAX_PATH];
static volatile bool gUpdateBusy;

typedef struct {
  ULONG id;
  bool tip;
  bool confident;
  double x, y;  // millimetres
} Contact;

typedef struct {
  HANDLE handle;
  PHIDP_PREPARSED_DATA pp;
  USHORT slots[MAX_CONTACTS];
  bool slotHasConfidence[MAX_CONTACTS];
  int slotCount;
  bool hasCount;
  USHORT countLink;
  double mmPerUnitX, mmPerUnitY;
  bool usable;
  // hybrid-mode frame assembly: one frame may span several reports
  int expected;
  int collected;
  int scanTime;  // 100 us units, -1 if the touchpad doesn't report it
  Contact frame[MAX_CONTACTS];
} Device;

typedef enum { IDLE, ARMED, DRAGGING } State;

static HWND gWnd;
static Device gDevices[MAX_DEVICES];
static int gDeviceCount;

static State gState = IDLE;
static bool gReleasePending;
static bool gResync;
static Contact gPrev[MAX_CONTACTS];
static int gPrevCount;
static double gArmX, gArmY;
static double gCurX, gCurY;
static LONG gSentX, gSentY;
static LARGE_INTEGER gFreq, gLastFrame;
static HHOOK gMouseHook;
static bool gCancelPosted;
static UINT gTaskbarCreated;
static NOTIFYICONDATAW gNid;
static void audioTrayRemove(void);  // the audio icon (with the Nothing/CMF earphones code)
static void audioTrayUpdate(void);
static void padTrayRemove(void);    // the gamepad icon (after it)
static void padCheck(void);
static HICON gIcon;
static volatile HWND gHookWnd;          // remap thread's window
static volatile bool gPhysCtrl, gPhysAlt;  // physical Ctrl / Alt held (set by the remap thread)
static bool gDragRight;                 // current three-finger drag uses the right button
static HANDLE gMutex;
static UINT gQuitMsg;  // "Win-HelperQuit": a newer copy asks the running one to close
static void toggleSetting(bool *value);

static double gBinMm[LEARN_BINS], gBinPx[LEARN_BINS];
static bool gCurveDirty;
static int gSettingsSig[3];
static double gDragSpeed;
static double gSettleUntilMs;
static bool gRunAtStartup = true;  // settings.yaml: runAtStartup
static bool gRunAsAdmin = true;    // false once the admin prompt was declined (install-declined)
static bool gCheckUpdates = true;  // settings.yaml: checkForUpdatesOnStart
static int gLastScan = -1;
static bool gVelValid, gHolding;
static double gVx, gVy;  // trusted finger velocity, mm/ms
static double gHoldMs, gPendX, gPendY, gEntryJump;
static struct {
  bool active, warm;
  double fx, fy, ms;
  POINT start;
} gWin;

// ---------------------------------------------------------------- device setup

static USAGE capUsage(const HIDP_VALUE_CAPS *c) {
  return c->IsRange ? c->Range.UsageMin : c->NotRange.Usage;
}

static double mmPerUnit(const HIDP_VALUE_CAPS *c, double fallbackMm) {
  double logical = (double)c->LogicalMax - (double)c->LogicalMin;
  if (logical <= 0) return 0.01;
  double physical = (double)c->PhysicalMax - (double)c->PhysicalMin;
  int exp = (int)(c->UnitsExp & 0xF);
  if (exp > 7) exp -= 16;
  double unitMm = 0;
  if ((c->Units & 0xFF) == 0x11) unitMm = 10.0;       // centimetre
  else if ((c->Units & 0xFF) == 0x13) unitMm = 25.4;  // inch
  double result = fallbackMm / logical;
  if (physical > 0 && unitMm > 0) {
    double r = physical * pow(10.0, exp) * unitMm / logical;
    if (r > 0.0005 && r < 1.0) result = r;
  }
  return result;
}

static void addSlot(Device *d, USHORT link) {
  for (int i = 0; i < d->slotCount; i++) if (d->slots[i] == link) return;
  if (d->slotCount >= MAX_CONTACTS) return;
  int i = d->slotCount++;
  while (i > 0 && d->slots[i - 1] > link) { d->slots[i] = d->slots[i - 1]; i--; }
  d->slots[i] = link;
}

static void setupDevice(Device *d) {
  UINT size = 0;
  if (GetRawInputDeviceInfoW(d->handle, RIDI_PREPARSEDDATA, NULL, &size) != 0 || size == 0) return;
  d->pp = (PHIDP_PREPARSED_DATA)malloc(size);
  if (!d->pp || GetRawInputDeviceInfoW(d->handle, RIDI_PREPARSEDDATA, d->pp, &size) == (UINT)-1) return;

  HIDP_CAPS caps;
  if (HidP_GetCaps(d->pp, &caps) != HIDP_STATUS_SUCCESS) return;

  USHORT nv = caps.NumberInputValueCaps;
  HIDP_VALUE_CAPS *vc = calloc(nv ? nv : 1, sizeof *vc);
  if (nv && HidP_GetValueCaps(HidP_Input, vc, &nv, d->pp) == HIDP_STATUS_SUCCESS) {
    bool gotX = false, gotY = false;
    for (int i = 0; i < nv; i++) {
      USAGE u = capUsage(&vc[i]);
      if (vc[i].UsagePage == PAGE_GENERIC && u == USAGE_X) {
        addSlot(d, vc[i].LinkCollection);
        if (!gotX) { d->mmPerUnitX = mmPerUnit(&vc[i], FALLBACK_PAD_WIDTH_MM); gotX = true; }
      } else if (vc[i].UsagePage == PAGE_GENERIC && u == USAGE_Y) {
        if (!gotY) { d->mmPerUnitY = mmPerUnit(&vc[i], FALLBACK_PAD_HEIGHT_MM); gotY = true; }
      } else if (vc[i].UsagePage == PAGE_DIGITIZER && u == USAGE_CONTACT_COUNT) {
        d->hasCount = true;
        d->countLink = vc[i].LinkCollection;
      }
    }
    if (!gotY) d->mmPerUnitY = d->mmPerUnitX;
  }
  free(vc);

  USHORT nb = caps.NumberInputButtonCaps;
  HIDP_BUTTON_CAPS *bc = calloc(nb ? nb : 1, sizeof *bc);
  if (nb && HidP_GetButtonCaps(HidP_Input, bc, &nb, d->pp) == HIDP_STATUS_SUCCESS) {
    for (int i = 0; i < nb; i++) {
      if (bc[i].UsagePage != PAGE_DIGITIZER) continue;
      USAGE lo = bc[i].IsRange ? bc[i].Range.UsageMin : bc[i].NotRange.Usage;
      USAGE hi = bc[i].IsRange ? bc[i].Range.UsageMax : bc[i].NotRange.Usage;
      if (USAGE_CONFIDENCE < lo || USAGE_CONFIDENCE > hi) continue;
      for (int s = 0; s < d->slotCount; s++)
        if (d->slots[s] == bc[i].LinkCollection) d->slotHasConfidence[s] = true;
    }
  }
  free(bc);

  d->usable = d->slotCount > 0 && d->hasCount;
  LOG("device %p: %d contact slots, count=%d, %.4f x %.4f mm/unit\n",
      d->handle, d->slotCount, d->hasCount, d->mmPerUnitX, d->mmPerUnitY);
}

static Device *deviceFor(HANDLE h) {
  for (int i = 0; i < gDeviceCount; i++) if (gDevices[i].handle == h) return &gDevices[i];
  if (gDeviceCount >= MAX_DEVICES) return NULL;
  Device *d = &gDevices[gDeviceCount++];
  memset(d, 0, sizeof *d);
  d->handle = h;
  setupDevice(d);
  return d;
}

// ---------------------------------------------------------------- mouse output

static void sendButton(DWORD flag) {
  INPUT in = { 0 };
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = flag;
  in.mi.dwExtraInfo = INPUT_MAGIC;
  SendInput(1, &in, sizeof in);
}

static void clampToMonitors(double *x, double *y) {
  POINT p = { (LONG)lround(*x), (LONG)lround(*y) };
  if (MonitorFromPoint(p, MONITOR_DEFAULTTONULL)) return;
  MONITORINFO mi = { .cbSize = sizeof mi };
  if (!GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi)) return;
  if (*x < mi.rcMonitor.left) *x = mi.rcMonitor.left;
  if (*x > mi.rcMonitor.right - 1) *x = mi.rcMonitor.right - 1;
  if (*y < mi.rcMonitor.top) *y = mi.rcMonitor.top;
  if (*y > mi.rcMonitor.bottom - 1) *y = mi.rcMonitor.bottom - 1;
}

static void syncCursor(void) {
  POINT p;
  GetCursorPos(&p);
  gCurX = p.x; gCurY = p.y;
  gSentX = p.x; gSentY = p.y;
}

// ---------------------------------------------------------------- speed curve

static int binFor(double speed) {
  int b = (int)floor(log(speed / LEARN_MIN_SPEED) / log(LEARN_MAX_SPEED / LEARN_MIN_SPEED) * LEARN_BINS);
  return b < 0 ? 0 : b >= LEARN_BINS ? LEARN_BINS - 1 : b;
}

static double binSpeed(int b) {
  return LEARN_MIN_SPEED * pow(LEARN_MAX_SPEED / LEARN_MIN_SPEED, (b + 0.5) / LEARN_BINS);
}

static int learnedBins(void) {
  int n = 0;
  for (int b = 0; b < LEARN_BINS; b++) if (gBinMm[b] >= LEARN_BIN_READY_MM) n++;
  return n;
}

static double fallbackGain(double speed) {
  double t = (speed - ACCEL_LOW_MM_PER_S) / (ACCEL_HIGH_MM_PER_S - ACCEL_LOW_MM_PER_S);
  if (t < 0) t = 0;
  if (t > 1) t = 1;
  t = t * t * (3 - 2 * t);
  return MIN_GAIN_PX_PER_MM + (MAX_GAIN_PX_PER_MM - MIN_GAIN_PX_PER_MM) * t;
}

// px per mm at a finger speed: interpolated between learned bins (on a log speed axis),
// forced non-decreasing since Windows' acceleration only ever increases with speed.
static double gainAt(double speed) {
  double ls[LEARN_BINS], g[LEARN_BINS];
  int n = 0;
  for (int b = 0; b < LEARN_BINS; b++) {
    if (gBinMm[b] < LEARN_BIN_READY_MM) continue;
    double gain = gBinPx[b] / gBinMm[b];
    if (n > 0 && gain < g[n - 1]) gain = g[n - 1];
    ls[n] = log(binSpeed(b));
    g[n++] = gain;
  }
  if (n == 0) return fallbackGain(speed);
  double l = log(speed > 0.01 ? speed : 0.01);
  if (l <= ls[0]) return g[0];
  if (l >= ls[n - 1]) return g[n - 1];
  for (int i = 1; i < n; i++)
    if (l <= ls[i]) return g[i - 1] + (g[i] - g[i - 1]) * (l - ls[i - 1]) / (ls[i] - ls[i - 1]);
  return g[n - 1];
}

static bool nearMonitorEdge(POINT p) {
  MONITORINFO mi = { .cbSize = sizeof mi };
  if (!GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi)) return true;
  return p.x <= mi.rcMonitor.left + 2 || p.x >= mi.rcMonitor.right - 3 ||
         p.y <= mi.rcMonitor.top + 2 || p.y >= mi.rcMonitor.bottom - 3;
}

static void learnReset(void) { gWin.active = gWin.warm = false; }

// Called for each frame where exactly one finger moves the cursor the normal way.
static void learnObserve(double dx, double dy, double dtMs) {
  if (!gWin.active) {
    gWin.active = true;
    gWin.fx = gWin.fy = gWin.ms = 0;
    GetCursorPos(&gWin.start);
  }
  gWin.fx += dx;
  gWin.fy += dy;
  gWin.ms += dtMs;
  // Slow movement gets a longer window, up to 200 ms, so it covers enough distance to
  // measure: in 50 ms the slowest speed range (4-5.5 mm/s) is under the 0.3 mm minimum,
  // which is why it was never learned.
  if (gWin.ms < LEARN_WINDOW_MS) return;
  if (hypot(gWin.fx, gWin.fy) < 0.6 && gWin.ms < 4 * LEARN_WINDOW_MS) return;

  POINT now;
  GetCursorPos(&now);
  double cx = now.x - gWin.start.x, cy = now.y - gWin.start.y;
  double fd = hypot(gWin.fx, gWin.fy), cd = hypot(cx, cy);
  double speed = fd / (gWin.ms / 1000.0);
  // Skip the first window of each stroke (Windows lags at the start), clamped cursors,
  // and anything where the cursor didn't move the way the finger did (e.g. a mouse).
  bool good = gWin.warm && fd > 0.3 && cd > 0 && !nearMonitorEdge(now) &&
              (gWin.fx * cx + gWin.fy * cy) / (fd * cd) > 0.94;
  if (good) {
    int b = binFor(speed);
    gBinMm[b] += fd;
    gBinPx[b] += cd;
    if (gBinMm[b] > LEARN_BIN_CAP_MM) {
      double k = LEARN_BIN_CAP_MM / gBinMm[b];
      gBinMm[b] *= k;
      gBinPx[b] *= k;
    }
    gCurveDirty = true;
    LOG("learn %6.1f mm/s -> %5.2f px/mm (bin %d now %5.2f)\n", speed, cd / fd, b, gBinPx[b] / gBinMm[b]);
  }
  gWin.warm = true;
  gWin.start = now;
  gWin.fx = gWin.fy = gWin.ms = 0;
}

// Pointer-related Windows settings. If any change, the learned curve is thrown away.
static void readSettingsSig(int sig[3]) {
  DWORD v = 0, size = sizeof v;
  sig[0] = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad",
                        L"CursorSpeed", RRF_RT_REG_DWORD, NULL, &v, &size) == ERROR_SUCCESS ? (int)v : -1;
  int speed = 0, mouse[3] = { 0 };
  SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0);
  SystemParametersInfoW(SPI_GETMOUSE, 0, mouse, 0);
  sig[1] = speed;
  sig[2] = mouse[2];
}

static bool curvePath(wchar_t *path, size_t n, bool createDir) {
  const wchar_t *appData = _wgetenv(L"APPDATA");
  if (!appData) return false;
  _snwprintf(path, n, L"%ls\\Win-Helper", appData);
  if (createDir) CreateDirectoryW(path, NULL);
  _snwprintf(path, n, L"%ls\\Win-Helper\\speed-curve.txt", appData);
  return true;
}

static void curveSave(void) {
  wchar_t path[MAX_PATH], tmp[MAX_PATH + 8];
  if (!curvePath(path, MAX_PATH, true)) return;
  _snwprintf(tmp, MAX_PATH + 8, L"%ls.tmp", path);
  FILE *f = _wfopen(tmp, L"w");
  if (!f) return;
  fprintf(f, "# Win-Helper learned speed curve: bin speed_mm_per_s finger_mm cursor_px\n");
  fprintf(f, "settings %d %d %d\n", gSettingsSig[0], gSettingsSig[1], gSettingsSig[2]);
  for (int b = 0; b < LEARN_BINS; b++)
    fprintf(f, "%d %.1f %.3f %.3f\n", b, binSpeed(b), gBinMm[b], gBinPx[b]);
  fclose(f);
  MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
  gCurveDirty = false;
  LOG("saved speed curve (%d/%d ranges learned)\n", learnedBins(), LEARN_BINS);
}

static void curveClear(void) {
  memset(gBinMm, 0, sizeof gBinMm);
  memset(gBinPx, 0, sizeof gBinPx);
  learnReset();
  gCurveDirty = true;
}

static void curveLoad(void) {
  readSettingsSig(gSettingsSig);
  wchar_t path[MAX_PATH];
  if (!curvePath(path, MAX_PATH, false)) return;
  FILE *f = _wfopen(path, L"r");
  if (!f) return;
  char line[256];
  int sig[3];
  bool sameSettings = false;
  while (fgets(line, sizeof line, f)) {
    int b;
    double speed, mm, px;
    if (sscanf(line, "settings %d %d %d", &sig[0], &sig[1], &sig[2]) == 3)
      sameSettings = memcmp(sig, gSettingsSig, sizeof sig) == 0;
    else if (sscanf(line, "%d %lf %lf %lf", &b, &speed, &mm, &px) == 4 && b >= 0 && b < LEARN_BINS && mm >= 0 && px >= 0) {
      gBinMm[b] = mm;
      gBinPx[b] = px;
    }
  }
  fclose(f);
  if (!sameSettings) { curveClear(); LOG("pointer settings changed since last run: relearning\n"); }
  LOG("loaded speed curve (%d/%d ranges learned)\n", learnedBins(), LEARN_BINS);
}

static void checkSettings(void) {
  int sig[3];
  readSettingsSig(sig);
  if (memcmp(sig, gSettingsSig, sizeof sig) == 0) return;
  memcpy(gSettingsSig, sig, sizeof sig);
  curveClear();
  curveSave();
  LOG("pointer settings changed: relearning\n");
}

// ---------------------------------------------------------------- mouse output (drag)

static void moveCursor(double dxMm, double dyMm, double dtMs) {
  double dist = hypot(dxMm, dyMm);
  double inst = dist / (dtMs / 1000.0);
  gDragSpeed += (inst - gDragSpeed) * (1.0 - exp(-dtMs / SPEED_SMOOTH_MS));
  if (dist <= 0) return;
  double gain = gainAt(gDragSpeed);

  gCurX += dxMm * gain;
  gCurY += dyMm * gain;
  clampToMonitors(&gCurX, &gCurY);

  LONG ix = (LONG)lround(gCurX), iy = (LONG)lround(gCurY);
  if (ix == gSentX && iy == gSentY) return;
  LARGE_INTEGER t0, t1;
  if (gDebugOn) {
    POINT actual;  // where Windows has the cursor vs. where we last put it
    GetCursorPos(&actual);
    if (labs(actual.x - gSentX) + labs(actual.y - gSentY) > 2)
      LOG("  cursor is %ld,%ld px behind where we put it\n", gSentX - actual.x, gSentY - actual.y);
    QueryPerformanceCounter(&t0);
  }

  int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  INPUT in = { 0 };
  in.type = INPUT_MOUSE;
  in.mi.dx = (LONG)((((LONGLONG)(ix - vx)) * 65536 + vw - 1) / vw);
  in.mi.dy = (LONG)((((LONGLONG)(iy - vy)) * 65536 + vh - 1) / vh);
  in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
  in.mi.dwExtraInfo = INPUT_MAGIC;
  SendInput(1, &in, sizeof in);
  if (gDebugOn) {
    QueryPerformanceCounter(&t1);
    double sendMs = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)gFreq.QuadPart;
    if (sendMs > 2) LOG("  moving the cursor took %.1f ms\n", sendMs);
  }
  gSentX = ix; gSentY = iy;
}

// ---------------------------------------------------------------- gesture logic

// While the fingers are lifted (grace period), any other cursor movement means the
// user is done: swallow that movement, then drop at the position the drag ended.
static LRESULT CALLBACK mouseHook(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION && wp == WM_MOUSEMOVE && gReleasePending &&
      ((const MSLLHOOKSTRUCT *)lp)->dwExtraInfo != INPUT_MAGIC) {
    const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)lp;
    if (gCancelPosted) return 1;
    if (labs(m->pt.x - gSentX) > CANCEL_MOVE_PX || labs(m->pt.y - gSentY) > CANCEL_MOVE_PX) {
      gCancelPosted = true;
      PostMessageW(gWnd, WM_CANCEL_DRAG, 0, 0);
      return 1;
    }
  }
  return CallNextHookEx(gMouseHook, code, wp, lp);
}

static void beginGracePeriod(void) {
  gReleasePending = true;
  gCancelPosted = false;
  SetTimer(gWnd, TIMER_RELEASE, RELEASE_DELAY_MS, NULL);
  if (!gMouseHook) gMouseHook = SetWindowsHookExW(WH_MOUSE_LL, mouseHook, GetModuleHandleW(NULL), 0);
}

static void stopGracePeriod(void) {
  KillTimer(gWnd, TIMER_RELEASE);
  if (gMouseHook) { UnhookWindowsHookEx(gMouseHook); gMouseHook = NULL; }
  gReleasePending = false;
  gCancelPosted = false;
}

static void endDrag(void) {
  stopGracePeriod();
  if (gState == DRAGGING) {
    sendButton(gDragRight ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP);
    LOG("drag end\n");
  }
  gState = IDLE;
}

// Pairs each contact in a[] with one in b[] (same count) so the total squared distance is
// smallest. Brute force is fine: there are at most a handful of fingers.
static double gBestCost;
static int gBest[MAX_CONTACTS], gCurPerm[MAX_CONTACTS];
static bool gUsedSlot[MAX_CONTACTS];

static void assignRec(const Contact *a, const Contact *b, int n, int i, double cost) {
  if (cost >= gBestCost) return;
  if (i == n) { gBestCost = cost; memcpy(gBest, gCurPerm, sizeof(int) * n); return; }
  for (int j = 0; j < n; j++) {
    if (gUsedSlot[j]) continue;
    double ex = a[i].x - b[j].x, ey = a[i].y - b[j].y;
    gUsedSlot[j] = true;
    gCurPerm[i] = j;
    assignRec(a, b, n, i + 1, cost + ex * ex + ey * ey);
    gUsedSlot[j] = false;
  }
}

static void pairContacts(const Contact *a, const Contact *b, int n, int *perm) {
  if (n <= 6) {
    gBestCost = INFINITY;
    memset(gUsedSlot, 0, sizeof gUsedSlot);
    assignRec(a, b, n, 0, 0);
    memcpy(perm, gBest, sizeof(int) * n);
    return;
  }
  for (int i = 0; i < n; i++) {  // unlikely: fall back to contact IDs
    perm[i] = i;
    for (int j = 0; j < n; j++) if (a[i].id == b[j].id) { perm[i] = j; break; }
  }
}

static bool sameFingers(const Contact *a, int na, const Contact *b, int nb) {
  if (na != nb) return false;
  for (int i = 0; i < na; i++) {
    bool found = false;
    for (int j = 0; j < nb && !found; j++) found = a[i].id == b[j].id;
    if (!found) return false;
  }
  return true;
}

static void resetMotionFilter(void) { gVelValid = gHolding = false; }

// Holds back physically impossible jumps; see the notes at the top of the file. Works in
// mm per touchpad report: how far this report's movement is from what the trusted speed
// predicts.
static void filterMotion(double *dx, double *dy, double dtMs) {
  if (!gVelValid) { gVx = gVy = 0; gVelValid = true; }  // fingers that just landed are at rest
  double ex = gVx * dtMs, ey = gVy * dtMs;              // movement the trusted speed predicts
  double jump = hypot(*dx - ex, *dy - ey);
  if (!gHolding) {
    // Plausible: a small change, or one a hand can make (slowing down or stopping is
    // always plausible, and speeding up only so fast).
    if (jump <= SPIKE_MM || hypot(*dx, *dy) <= SPIKE_RATIO * hypot(ex, ey)) {
      gVx = *dx / dtMs; gVy = *dy / dtMs;
      return;
    }
    gHolding = true;
    gHoldMs = 0;
    gPendX = gPendY = 0;
    gEntryJump = jump;
    LOG("sudden jump of %.1f mm/frame, holding back\n", jump);
  } else if (jump < 0.5 * gEntryJump) {
    LOG("jump snapped back after %.0f ms: discarded %.1f mm\n", gHoldMs, hypot(gPendX, gPendY));
    gHolding = false;
    gVx = *dx / dtMs; gVy = *dy / dtMs;
    return;
  }
  gHoldMs += dtMs;  // meanwhile, continue at the trusted speed
  gPendX += *dx - ex;
  gPendY += *dy - ey;
  if (gHoldMs >= SPIKE_HOLD_MS) {
    LOG("jump persisted: catching up %.1f mm\n", hypot(gPendX, gPendY));
    gVx = *dx / dtMs; gVy = *dy / dtMs;
    *dx = ex + gPendX;
    *dy = ey + gPendY;
    gHolding = false;
    return;
  }
  *dx = ex;
  *dy = ey;
}

static void processFrame(const Contact *all, int n, int scanTime) {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  double dtMs = (double)(now.QuadPart - gLastFrame.QuadPart) * 1000.0 / (double)gFreq.QuadPart;
  gLastFrame = now;
  if (scanTime >= 0 && gLastScan >= 0) {
    int d = (scanTime - gLastScan) & 0xFFFF;
    if (d > 0 && d < 2000) dtMs = d / 10.0;
  }
  gLastScan = scanTime;
  if (dtMs < 1) dtMs = 1;
  if (dtMs > 50) dtMs = 50;

  Contact active[MAX_CONTACTS];
  int count = 0;
  int touching = 0;
  for (int i = 0; i < n; i++) {
    if (all[i].tip) touching++;
    if (all[i].tip && all[i].confident) active[count++] = all[i];
  }
  // Debug log: how many fingers the touchpad reports, and how many it flags as a possible
  // palm (those are ignored, as Windows does), whenever that changes.
  static int lastTouching = -1, lastCount = -1;
  if (touching != lastTouching || count != lastCount) {
    if (touching != count) LOG("touchpad: %d touching, %d flagged as a possible palm\n", touching, touching - count);
    else LOG("touchpad: %d touching\n", touching);
    lastTouching = touching;
    lastCount = count;
  }

  double nowMs = (double)now.QuadPart * 1000.0 / (double)gFreq.QuadPart;
  if (!sameFingers(active, count, gPrev, gPrevCount)) {
    gSettleUntilMs = nowMs + SETTLE_MS;
    if (gState != IDLE) LOG("fingers %d -> %d, settling\n", gPrevCount, count);
  }
  bool settling = nowMs < gSettleUntilMs;

  // The movement of the finger that moved most.
  double dx = 0, dy = 0;
  int used = 0;
  if (!settling && count > 0 && count == gPrevCount) {
    int perm[MAX_CONTACTS];
    double best = -1;
    pairContacts(active, gPrev, count, perm);
    for (int i = 0; i < count; i++) {
      double fx = active[i].x - gPrev[perm[i]].x, fy = active[i].y - gPrev[perm[i]].y;
      if (hypot(fx, fy) > best) { best = hypot(fx, fy); dx = fx; dy = fy; }
    }
    used = count;
  }
  if (used && count == DRAG_FINGERS && (gState == ARMED || gState == DRAGGING)) {
    double rx = dx, ry = dy;
    (void)rx; (void)ry;  // only used by the debug log
    filterMotion(&dx, &dy, dtMs);
    if (gState == DRAGGING && !gReleasePending)
      LOG("move %6.2f,%6.2f mm in %4.1f ms (raw %6.2f,%6.2f) gain %.1f px/mm\n", dx, dy, dtMs, rx, ry, gainAt(gDragSpeed));
  } else {
    resetMotionFilter();
  }

  // One finger, nothing of ours going on: Windows is moving the cursor. Learn from it.
  if (count == 1 && gPrevCount == 1 && used == 1 && gState == IDLE && !gReleasePending)
    learnObserve(dx, dy, dtMs);
  else
    learnReset();

  if (count == DRAG_FINGERS) {
    switch (gState) {
      case IDLE:
        if (!gThreeFingerDrag) break;  // turned off in the settings
        gState = ARMED;
        gArmX = gArmY = 0;
        break;
      case ARMED:
        gArmX += dx; gArmY += dy;
        if (hypot(gArmX, gArmY) >= START_THRESHOLD_MM) {
          syncCursor();
          gDragSpeed = 0;
          // Alt held as the drag starts: right-button drag (the app sees a plain
          // right-button drag, without Alt).
          gDragRight = gPhysAlt && gAltClick;
          if (gDragRight && gHookWnd) SendMessageW(gHookWnd, WM_HOOK_LIFT, 0, 0);
          sendButton(gDragRight ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN);
          gState = DRAGGING;
          LOG("drag start%s\n", gDragRight ? " (right button)" : "");
        }
        break;
      case DRAGGING:
        if (gReleasePending) {
          stopGracePeriod();
          gResync = true;
        }
        if (gResync) { syncCursor(); gDragSpeed = 0; gResync = false; }
        moveCursor(dx, dy, dtMs);
        break;
    }
  } else {
    if (gState == ARMED) gState = IDLE;
    else if (gState == DRAGGING && !gReleasePending) beginGracePeriod();
  }

  memcpy(gPrev, active, sizeof(Contact) * count);
  gPrevCount = count;
}

static void handleReport(Device *d, PCHAR rep, ULONG len) {
  ULONG cc = 0;
  if (HidP_GetUsageValue(HidP_Input, PAGE_DIGITIZER, d->countLink, USAGE_CONTACT_COUNT,
                         &cc, d->pp, rep, len) == HIDP_STATUS_SUCCESS && cc > 0) {
    d->expected = cc > MAX_CONTACTS ? MAX_CONTACTS : (int)cc;
    d->collected = 0;
    ULONG st;
    d->scanTime = HidP_GetUsageValue(HidP_Input, PAGE_DIGITIZER, d->countLink, USAGE_SCAN_TIME,
                                     &st, d->pp, rep, len) == HIDP_STATUS_SUCCESS ? (int)(st & 0xFFFF) : -1;
  }
  if (d->expected == 0) return;

  for (int s = 0; s < d->slotCount && d->collected < d->expected; s++) {
    USHORT link = d->slots[s];
    ULONG id, x, y;
    if (HidP_GetUsageValue(HidP_Input, PAGE_DIGITIZER, link, USAGE_CONTACT_ID, &id, d->pp, rep, len) != HIDP_STATUS_SUCCESS) continue;
    if (HidP_GetUsageValue(HidP_Input, PAGE_GENERIC, link, USAGE_X, &x, d->pp, rep, len) != HIDP_STATUS_SUCCESS) continue;
    if (HidP_GetUsageValue(HidP_Input, PAGE_GENERIC, link, USAGE_Y, &y, d->pp, rep, len) != HIDP_STATUS_SUCCESS) continue;

    USAGE usages[32];
    ULONG nu = 32;
    bool tip = false, conf = false;
    if (HidP_GetUsages(HidP_Input, PAGE_DIGITIZER, link, usages, &nu, d->pp, rep, len) == HIDP_STATUS_SUCCESS)
      for (ULONG k = 0; k < nu; k++) {
        if (usages[k] == USAGE_TIP_SWITCH) tip = true;
        if (usages[k] == USAGE_CONFIDENCE) conf = true;
      }
    if (!USE_PALM_REJECTION || !d->slotHasConfidence[s]) conf = true;

    Contact *c = &d->frame[d->collected++];
    c->id = id;
    c->tip = tip;
    c->confident = conf;
    c->x = x * d->mmPerUnitX;
    c->y = y * d->mmPerUnitY;
  }

  if (d->collected >= d->expected) {
    processFrame(d->frame, d->collected, d->scanTime);
    d->expected = 0;
    d->collected = 0;
  }
}

static void onRawInput(HRAWINPUT h) {
  static BYTE *buf;
  static UINT bufSize;
  UINT size = 0;
  if (GetRawInputData(h, RID_INPUT, NULL, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0) return;
  if (size > bufSize) {
    free(buf);
    buf = malloc(size);
    bufSize = buf ? size : 0;
    if (!buf) return;
  }
  if (GetRawInputData(h, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == (UINT)-1) return;

  RAWINPUT *ri = (RAWINPUT *)buf;
  if (ri->header.dwType != RIM_TYPEHID) return;
  Device *d = deviceFor(ri->header.hDevice);
  if (!d || !d->usable) return;

  BYTE *rep = ri->data.hid.bRawData;
  for (DWORD i = 0; i < ri->data.hid.dwCount; i++)
    handleReport(d, (PCHAR)(rep + i * ri->data.hid.dwSizeHid), ri->data.hid.dwSizeHid);
}

// ---------------------------------------------------------------- key remap table
//
// Filled from the "keyboardRemaps" section of settings.yaml (defaults below), read by the
// keyboard hook. Written as text like "Ctrl+Shift+7": modifiers, then one key.

#define KM_CTRL  1
#define KM_ALT   2
#define KM_SHIFT 4
#define KM_WIN   8
#define MAX_REMAPS 128

typedef struct {
  BYTE mods;
  UINT vk;      // a fixed key, or 0 when the key is given as a character:
  wchar_t ch;   // looked up on the current keyboard layout when used
} KeySpec;

typedef struct {
  KeySpec from, to;
  char fromText[48], toText[48];  // as written in the file
} Remap;

static Remap gRemaps[MAX_REMAPS];
static int gRemapCount;
static SRWLOCK gRemapLock = SRWLOCK_INIT;

// The remaps a new key-remaps.yaml starts with.
static const char *const kDefaultRemaps[][2] = {
  { "Ctrl+Q", "Alt+F4" },
  { "Ctrl+D", "Delete" },           { "Ctrl+Backspace", "Delete" },
  { "Ctrl+Shift+3", "Win+PrintScreen" }, { "Ctrl+Shift+4", "Win+Shift+S" },
};

static const struct { const char *name; UINT vk; } kKeyNames[] = {
  { "Delete", VK_DELETE }, { "Del", VK_DELETE }, { "Backspace", VK_BACK }, { "Enter", VK_RETURN },
  { "Return", VK_RETURN }, { "Tab", VK_TAB }, { "Esc", VK_ESCAPE }, { "Escape", VK_ESCAPE },
  { "Space", VK_SPACE }, { "Left", VK_LEFT }, { "Right", VK_RIGHT }, { "Up", VK_UP }, { "Down", VK_DOWN },
  { "Home", VK_HOME }, { "End", VK_END }, { "PageUp", VK_PRIOR }, { "PgUp", VK_PRIOR },
  { "PageDown", VK_NEXT }, { "PgDn", VK_NEXT }, { "Insert", VK_INSERT }, { "Ins", VK_INSERT },
  { "PrintScreen", VK_SNAPSHOT },
};

// Parses "Ctrl+Shift+7", "Delete", "Ctrl+<", "Ctrl++" ... On failure, why says what's wrong.
static bool parseKeySpec(const char *text, KeySpec *k, char *why, size_t whyLen) {
  memset(k, 0, sizeof *k);
  size_t len = strlen(text);
  if (len == 0) { snprintf(why, whyLen, "no key given"); return false; }
  // The key is after the last "+", except that a trailing "++" (or just "+") means the + key.
  size_t keyStart;
  if (text[len - 1] == '+') keyStart = len - 1;
  else { const char *plus = strrchr(text, '+'); keyStart = plus ? (size_t)(plus - text) + 1 : 0; }
  const char *key = text + keyStart;
  if (!*key) { snprintf(why, whyLen, "no key after the last +"); return false; }

  // modifiers: everything before the key, separated by "+"
  char mods[48];
  size_t modLen = keyStart ? keyStart - 1 : 0;  // drop the "+" before the key
  if (modLen >= sizeof mods) { snprintf(why, whyLen, "too long"); return false; }
  memcpy(mods, text, modLen);
  mods[modLen] = 0;
  for (char *tok = modLen ? mods : NULL, *next; tok; tok = next) {
    next = strchr(tok, '+');
    if (next) *next++ = 0;
    if (_stricmp(tok, "Ctrl") == 0 || _stricmp(tok, "Control") == 0) k->mods |= KM_CTRL;
    else if (_stricmp(tok, "Alt") == 0) k->mods |= KM_ALT;
    else if (_stricmp(tok, "Shift") == 0) k->mods |= KM_SHIFT;
    else if (_stricmp(tok, "Win") == 0 || _stricmp(tok, "Windows") == 0) k->mods |= KM_WIN;
    else { snprintf(why, whyLen, "unknown modifier \"%s\" (use Ctrl, Alt, Shift or Win)", tok); return false; }
  }

  // the key: a name, a letter or digit, F1-F24, or one character typed by its own key
  for (size_t i = 0; i < sizeof kKeyNames / sizeof *kKeyNames; i++)
    if (_stricmp(key, kKeyNames[i].name) == 0) { k->vk = kKeyNames[i].vk; return true; }
  if ((key[0] == 'F' || key[0] == 'f') && key[1] >= '1' && key[1] <= '9') {
    int n = atoi(key + 1);
    bool digits = strspn(key + 1, "0123456789") == strlen(key + 1);
    if (digits && n >= 1 && n <= 24) { k->vk = VK_F1 + n - 1; return true; }
  }
  wchar_t w[4];
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, key, -1, w, 4);
  if (n == 2) {  // exactly one character (plus the terminator)
    if (w[0] >= 'a' && w[0] <= 'z') { k->vk = w[0] - 'a' + 'A'; return true; }
    if ((w[0] >= 'A' && w[0] <= 'Z') || (w[0] >= '0' && w[0] <= '9')) { k->vk = w[0]; return true; }
    if (w[0] > ' ') { k->ch = w[0]; return true; }
  }
  snprintf(why, whyLen, "unknown key \"%s\"", key);
  return false;
}

// One "keys you press": "keys sent instead" entry, checked. Adds it (replacing an entry
// for the same keys) or explains why not.
static bool addRemap(Remap *list, int *count, const char *from, const char *to, char *why, size_t whyLen) {
  Remap r;
  memset(&r, 0, sizeof r);
  char reason[120];
  if (!parseKeySpec(from, &r.from, reason, sizeof reason)) { snprintf(why, whyLen, "\"%s\": %s", from, reason); return false; }
  if (!parseKeySpec(to, &r.to, reason, sizeof reason)) { snprintf(why, whyLen, "\"%s\": %s", to, reason); return false; }
  if (r.from.mods & KM_WIN) {
    snprintf(why, whyLen, "\"%s\": Win can't be used in the keys you press", from);
    return false;
  }
  if (r.from.mods == KM_ALT && r.from.vk == 'W') {
    snprintf(why, whyLen, "\"%s\": Alt+W is the Windows key and can't be changed", from);
    return false;
  }
  snprintf(r.fromText, sizeof r.fromText, "%s", from);
  snprintf(r.toText, sizeof r.toText, "%s", to);
  for (int i = 0; i < *count; i++)
    if (list[i].from.mods == r.from.mods && list[i].from.vk == r.from.vk && list[i].from.ch == r.from.ch) {
      list[i] = r;
      return true;
    }
  if (*count >= MAX_REMAPS) { snprintf(why, whyLen, "more than %d remaps", MAX_REMAPS); return false; }
  list[(*count)++] = r;
  return true;
}

// Adds the default remaps to what the list already has.
static void defaultRemaps(Remap *list, int *count) {
  char why[160];
  for (size_t i = 0; i < sizeof kDefaultRemaps / sizeof *kDefaultRemaps; i++)
    addRemap(list, count, kDefaultRemaps[i][0], kDefaultRemaps[i][1], why, sizeof why);
}

static void setRemaps(const Remap *list, int count) {
  AcquireSRWLockExclusive(&gRemapLock);
  memcpy(gRemaps, list, sizeof(Remap) * count);
  gRemapCount = count;
  ReleaseSRWLockExclusive(&gRemapLock);
}

// ---------------------------------------------------------------- remaps (own thread)
//
// Works like AutoHotkey: low-level hooks see every key and click before apps do, can
// swallow it, and send something else instead. Kept on its own high-priority thread so
// touchpad processing can never delay typing.

static const UINT kMods[] = { VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU, VK_LSHIFT, VK_RSHIFT, VK_LWIN, VK_RWIN };
#define N_MODS (sizeof kMods / sizeof *kMods)

static bool kPhys[256];      // keys physically held
static bool kLog[256];       // modifier state as Windows currently sees it
static bool kSup[256];       // modifiers hidden from apps for a remapped click, until released
static bool kSwallowUp[256]; // hotkey keys whose release must be swallowed too
static bool gClickRemapped;
static bool gWinFromW;       // left Alt+W is being held as the Windows key
static bool gAltGrDown;      // AltGr is held (it sends a hidden left Ctrl along with right Alt)

static bool isMod(UINT vk) {
  for (size_t i = 0; i < N_MODS; i++) if (kMods[i] == vk) return true;
  return false;
}

static bool isExtendedVk(UINT vk) {
  switch (vk) {
    case VK_DELETE: case VK_INSERT: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
    case VK_LWIN: case VK_RWIN: case VK_RCONTROL: case VK_RMENU:
      return true;
  }
  return false;
}

static void sendKey(UINT vk, bool down) {
  INPUT in = { 0 };
  in.type = INPUT_KEYBOARD;
  in.ki.wVk = (WORD)vk;
  in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
  in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (isExtendedVk(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
  in.ki.dwExtraInfo = INPUT_MAGIC;
  SendInput(1, &in, sizeof in);
  if (vk < 256) kLog[vk] = down;
}

// Are the Windows keys Ctrl right now? (keyboardWindowsKeysAsCtrl)
static bool winIsCtrl(void) { return gWinAsCtrl; }

// Is a key physically held that makes this modifier down? (A Ctrl key, or its side's
// Windows key while those are Ctrl.)
static bool physFor(UINT vk) {
  if (vk == VK_LCONTROL) return kPhys[VK_LCONTROL] || (winIsCtrl() && kPhys[VK_LWIN]);
  if (vk == VK_RCONTROL) return kPhys[VK_RCONTROL] || (winIsCtrl() && kPhys[VK_RWIN]);
  return kPhys[vk];
}

// What Windows should currently see for a modifier, given the physical keys.
static bool wantDown(UINT vk) {
  if (kSup[vk]) return false;
  if ((vk == VK_LWIN || vk == VK_RWIN) && winIsCtrl()) return false;  // the Windows keys are Ctrl
  return physFor(vk);
}

static void updatePhysFlags(void) {
  gPhysCtrl = kPhys[VK_LCONTROL] || kPhys[VK_RCONTROL];
  gPhysAlt = kPhys[VK_LMENU] || kPhys[VK_RMENU];
}

// Hide Ctrl and Alt from apps (for a remapped click). They stay hidden until released,
// or until another key needs them (then they are pressed again first).
// Hides the given modifiers from apps until they're released (or another key needs them).
static void hideModifiers(const UINT *mods, int n) {
  // Releasing Alt right after pressing it would open the window's menu bar. A dummy key
  // in between (unassigned vk E8, as AutoHotkey does) prevents that.
  if (kLog[VK_LMENU] || kLog[VK_RMENU]) { sendKey(0xE8, true); sendKey(0xE8, false); }
  for (int i = 0; i < n; i++) {
    if (kLog[mods[i]]) sendKey(mods[i], false);
    if (wantDown(mods[i])) kSup[mods[i]] = true;
  }
}

static void liftForRightClick(void) {
  const UINT mods[] = { VK_LMENU, VK_RMENU };
  hideModifiers(mods, 2);
}

// Returns true if anything had to be pressed again (the triggering event must then be
// swallowed and replayed so it arrives after the modifiers).
static bool restoreHidden(void) {
  bool any = false;
  for (size_t i = 0; i < N_MODS; i++) {
    UINT vk = kMods[i];
    if (!kSup[vk]) continue;
    kSup[vk] = false;
    if (wantDown(vk) && !kLog[vk]) { sendKey(vk, true); any = true; }
  }
  return any;
}

// AutoHotkey-style Send: modifiers that aren't part of the combination are released for
// the moment, missing ones pressed, then everything is put back as it was. Alt is the
// exception: it stays hidden until released (or until another key needs it), since
// pressing it again and then releasing it would activate the window's menu bar.
static void sendCombo(bool ctrl, bool alt, bool shift, bool win, UINT vk) {
  const bool want[N_MODS] = { ctrl, ctrl, alt, alt, shift, shift, win, win };
  bool lifted[N_MODS] = { 0 }, pressed[N_MODS] = { 0 };
  if (!alt && (kLog[VK_LMENU] || kLog[VK_RMENU])) { sendKey(0xE8, true); sendKey(0xE8, false); }
  for (size_t i = 0; i < N_MODS; i++)
    if (kLog[kMods[i]] && !want[i]) { sendKey(kMods[i], false); lifted[i] = true; }
  for (size_t i = 0; i < N_MODS; i += 2)  // pairs: left, right
    if (want[i] && !kLog[kMods[i]] && !kLog[kMods[i + 1]]) { sendKey(kMods[i], true); pressed[i] = true; }
  sendKey(vk, true);
  sendKey(vk, false);
  for (size_t i = 0; i < N_MODS; i++) if (pressed[i]) sendKey(kMods[i], false);
  for (size_t i = 0; i < N_MODS; i++) {
    if (!lifted[i] || !wantDown(kMods[i])) continue;
    if (kMods[i] == VK_LMENU || kMods[i] == VK_RMENU) kSup[kMods[i]] = true;
    else sendKey(kMods[i], true);
  }
}

// The key that types a character on the current keyboard layout (like AutoHotkey's ^<).
static UINT charVk(wchar_t ch, UINT fallback) {
  HKL hkl = GetKeyboardLayout(GetWindowThreadProcessId(GetForegroundWindow(), NULL));
  SHORT r = VkKeyScanExW(ch, hkl);
  if (r == -1 || (r & 0xFF00)) return fallback;  // needs Shift/AltGr: not a plain key
  return (UINT)(r & 0xFF);
}

// The key remaps. Returns true if the key was handled (and must be swallowed). Like
// AutoHotkey hotkeys, a remap fires only with exactly its modifiers held.
static bool runHotkey(UINT vk) {
  BYTE mods = (kLog[VK_LCONTROL] || kLog[VK_RCONTROL] ? KM_CTRL : 0) |
              // Right Alt counts as Alt only on layouts without AltGr: AltGr keeps typing its
              // characters (@ { [ ...) even when Alt+key is remapped.
              (kLog[VK_LMENU] || (kLog[VK_RMENU] && !gAltGrDown) ? KM_ALT : 0) |
              (kLog[VK_LSHIFT] || kLog[VK_RSHIFT] ? KM_SHIFT : 0) |
              (kLog[VK_LWIN] || kLog[VK_RWIN] ? KM_WIN : 0);
  if (mods & KM_WIN) return false;
  KeySpec out;
  bool found = false;
  AcquireSRWLockShared(&gRemapLock);
  for (int i = 0; i < gRemapCount && !found; i++) {
    const Remap *r = &gRemaps[i];
    if (r->from.mods != mods) continue;
    UINT fromVk = r->from.vk ? r->from.vk : charVk(r->from.ch, 0);
    if (!fromVk || fromVk != vk) continue;
    out = r->to;
    found = true;
    LOG("remap %s -> %s\n", r->fromText, r->toText);
  }
  ReleaseSRWLockShared(&gRemapLock);
  if (!found) return false;
  UINT outVk = out.vk ? out.vk : charVk(out.ch, 0);
  if (!outVk) return false;  // that character has no key of its own on this layout
  sendCombo(out.mods & KM_CTRL, out.mods & KM_ALT, out.mods & KM_SHIFT, out.mods & KM_WIN, outVk);
  return true;
}

static void replayKey(const KBDLLHOOKSTRUCT *kb) {
  INPUT in = { 0 };
  in.type = INPUT_KEYBOARD;
  in.ki.wVk = (WORD)kb->vkCode;
  in.ki.wScan = (WORD)kb->scanCode;
  in.ki.dwFlags = (kb->flags & LLKHF_EXTENDED) ? KEYEVENTF_EXTENDEDKEY : 0;
  in.ki.dwExtraInfo = INPUT_MAGIC;
  SendInput(1, &in, sizeof in);
}

static LRESULT CALLBACK keyboardHook(int code, WPARAM wp, LPARAM lp) {
  if (code != HC_ACTION) return CallNextHookEx(NULL, code, wp, lp);
  const KBDLLHOOKSTRUCT *kb = (const KBDLLHOOKSTRUCT *)lp;
  UINT vk = kb->vkCode;
  bool down = !(kb->flags & LLKHF_UP);
  if (kb->dwExtraInfo == INPUT_MAGIC || vk >= 256) return CallNextHookEx(NULL, code, wp, lp);
  // AltGr sends a fake left Ctrl along with right Alt: leave it alone (but note it).
  if (vk == VK_LCONTROL && (kb->scanCode & 0x200)) { gAltGrDown = down; return CallNextHookEx(NULL, code, wp, lp); }
  // In debug mode, Esc finishes it (and does nothing else, press and release).
  static bool escForDebug;
  if (vk == VK_ESCAPE && (gDebugOn || escForDebug)) {
    if (down && !escForDebug) { escForDebug = true; PostMessageW(gWnd, WM_DEBUG_ESCAPE, 0, 0); }
    if (!down) escForDebug = false;
    return 1;
  }

  if (isMod(vk)) {
    kPhys[vk] = down;
    UINT target = vk;
    if (winIsCtrl() && vk == VK_LWIN) target = VK_LCONTROL;
    if (winIsCtrl() && vk == VK_RWIN) target = VK_RCONTROL;
    if (!down && !physFor(target)) kSup[target] = false;
    updatePhysFlags();
    bool want = wantDown(target);
    // Pass the real event through only if it is what Windows should see (a release only
    // if Windows thinks the key is down: a hidden modifier's release is swallowed).
    if (vk == target && want == down && (down || kLog[target])) {
      kLog[target] = down;
      return CallNextHookEx(NULL, code, wp, lp);
    }
    if (want != kLog[target]) sendKey(target, want);
    return 1;  // swallowed: a Windows key as Ctrl, a hidden modifier, or no change for Windows
  }

  if (!down) {
    kPhys[vk] = false;
    if (vk == 'W' && gWinFromW) { gWinFromW = false; sendKey(VK_LWIN, false); return 1; }
    if (kSwallowUp[vk]) { kSwallowUp[vk] = false; return 1; }
    return CallNextHookEx(NULL, code, wp, lp);
  }
  kPhys[vk] = true;

  // While the Windows keys are Ctrl, left Alt+W is the Windows key, held for as long as W is: alone it opens Start, with
  // other keys it makes Windows-key combinations. Alt is hidden meanwhile (and pressed
  // again if a later key needs it). Right Alt is AltGr: left alone.
  if (vk == 'W' && gWinFromW) return 1;  // auto-repeat
  if (vk == 'W' && winIsCtrl() && kLog[VK_LMENU] && !kLog[VK_RMENU] && !kLog[VK_LCONTROL] && !kLog[VK_RCONTROL] &&
      !kLog[VK_LSHIFT] && !kLog[VK_RSHIFT] && !kLog[VK_LWIN] && !kLog[VK_RWIN]) {
    const UINT alts[] = { VK_LMENU };
    hideModifiers(alts, 1);
    sendKey(VK_LWIN, true);
    gWinFromW = true;
    LOG("Alt+W: Windows key down\n");
    return 1;
  }

  bool restored = gWinFromW ? false : restoreHidden();  // keep Alt hidden while Win is held
  if (runHotkey(vk)) { kSwallowUp[vk] = true; return 1; }
  if (restored) { replayKey(kb); return 1; }
  return CallNextHookEx(NULL, code, wp, lp);
}

static void sendMouse(DWORD flags, DWORD data) {
  INPUT in = { 0 };
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = flags;
  in.mi.mouseData = data;
  in.mi.dwExtraInfo = INPUT_MAGIC;
  SendInput(1, &in, sizeof in);
}

static LRESULT CALLBACK remapMouseHook(int code, WPARAM wp, LPARAM lp) {
  if (code != HC_ACTION) return CallNextHookEx(NULL, code, wp, lp);
  const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)lp;
  if (m->dwExtraInfo == INPUT_MAGIC || wp == WM_MOUSEMOVE) return CallNextHookEx(NULL, code, wp, lp);

  if (wp == WM_LBUTTONDOWN && gPhysAlt && gAltClick) {  // Alt+click: plain right-click
    liftForRightClick();
    sendMouse(MOUSEEVENTF_RIGHTDOWN, 0);
    gClickRemapped = true;
    LOG("click -> right click\n");
    return 1;
  }
  if (wp == WM_LBUTTONUP && gClickRemapped) {
    gClickRemapped = false;
    sendMouse(MOUSEEVENTF_RIGHTUP, 0);
    return 1;
  }
  // Anything else that may need the hidden modifiers (Ctrl+scroll to zoom, etc.)
  if (wp != WM_LBUTTONDOWN && wp != WM_LBUTTONUP && !gWinFromW && restoreHidden()) {
    DWORD data = HIWORD(m->mouseData);
    switch (wp) {
      case WM_MOUSEWHEEL:  sendMouse(MOUSEEVENTF_WHEEL, (DWORD)(LONG)(SHORT)data); break;
      case WM_MOUSEHWHEEL: sendMouse(MOUSEEVENTF_HWHEEL, (DWORD)(LONG)(SHORT)data); break;
      case WM_RBUTTONDOWN: sendMouse(MOUSEEVENTF_RIGHTDOWN, 0); break;
      case WM_RBUTTONUP:   sendMouse(MOUSEEVENTF_RIGHTUP, 0); break;
      case WM_MBUTTONDOWN: sendMouse(MOUSEEVENTF_MIDDLEDOWN, 0); break;
      case WM_MBUTTONUP:   sendMouse(MOUSEEVENTF_MIDDLEUP, 0); break;
      case WM_XBUTTONDOWN: sendMouse(MOUSEEVENTF_XDOWN, data); break;
      case WM_XBUTTONUP:   sendMouse(MOUSEEVENTF_XUP, data); break;
      default: return CallNextHookEx(NULL, code, wp, lp);
    }
    return 1;
  }
  return CallNextHookEx(NULL, code, wp, lp);
}

static LRESULT CALLBACK hookWndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_HOOK_LIFT) { liftForRightClick(); return 0; }
  if (msg == WM_SEND_COMBO) {
    sendCombo(lp & KM_CTRL, lp & KM_ALT, lp & KM_SHIFT, lp & KM_WIN, (UINT)wp);
    return 0;
  }
  return DefWindowProcW(w, msg, wp, lp);
}

static DWORD WINAPI remapThread(LPVOID unused) {
  (void)unused;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  HINSTANCE inst = GetModuleHandleW(NULL);
  WNDCLASSW wc = { 0 };
  wc.lpfnWndProc = hookWndProc;
  wc.hInstance = inst;
  wc.lpszClassName = L"Win-HelperRemaps";
  RegisterClassW(&wc);
  HWND w = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, inst, NULL);
  HHOOK kh = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHook, inst, 0);
  HHOOK mh = SetWindowsHookExW(WH_MOUSE_LL, remapMouseHook, inst, 0);
  LOG("remaps %s\n", kh && mh ? "active" : "FAILED to install");
  gHookWnd = w;

  MSG m;
  while (GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);

  gHookWnd = NULL;
  if (kh) UnhookWindowsHookEx(kh);
  if (mh) UnhookWindowsHookEx(mh);
  for (size_t i = 0; i < N_MODS; i++)  // never leave a key we pressed stuck down
    if (kLog[kMods[i]] && !kPhys[kMods[i]]) sendKey(kMods[i], false);
  if (kLog[VK_LCONTROL] && !kPhys[VK_LCONTROL]) sendKey(VK_LCONTROL, false);
  if (gClickRemapped) sendMouse(MOUSEEVENTF_RIGHTUP, 0);
  return 0;
}

// ---------------------------------------------------------------- tray icon

static bool lightTaskbar(void) {
  DWORD v = 0, size = sizeof v;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &v, &size) != ERROR_SUCCESS) return false;
  return v != 0;
}

// Keyboard-and-mouse glyph from the exe's resources: white or black to suit the taskbar.
static HICON makeIcon(void) {
  int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
  HICON icon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(lightTaskbar() ? 3 : 2),
                                 IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
  return icon ? icon : LoadIconW(NULL, IDI_APPLICATION);
}

static void trayAdd(void) {
  gNid.cbSize = sizeof gNid;
  gNid.hWnd = gWnd;
  gNid.uID = 1;
  gNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  gNid.uCallbackMessage = WM_TRAY;
  gNid.hIcon = gIcon;
  wcscpy(gNid.szTip, L"Win-Helper");
  // Explorer may not be up yet when started at logon: keep retrying.
  if (Shell_NotifyIconW(NIM_ADD, &gNid)) KillTimer(gWnd, TIMER_TRAY_RETRY);
  else SetTimer(gWnd, TIMER_TRAY_RETRY, 2000, NULL);
}

static void trayRefreshIcon(void) {
  HICON old = gIcon;
  gIcon = makeIcon();
  gNid.hIcon = gIcon;
  Shell_NotifyIconW(NIM_MODIFY, &gNid);
  if (old) DestroyIcon(old);
}

static bool gTpClickOpens;  // the notification showing is the touchpad instructions: a click opens Windows' settings

static void trayNotify(const wchar_t *title, const wchar_t *text) {
  gTpClickOpens = false;
  gNid.uFlags |= NIF_INFO;
  wcsncpy(gNid.szInfoTitle, title, 63);
  wcsncpy(gNid.szInfo, text, 255);
  gNid.dwInfoFlags = NIIF_INFO;
  Shell_NotifyIconW(NIM_MODIFY, &gNid);
  gNid.uFlags &= ~NIF_INFO;
}

static void quit(void) {
  if (gDebugOn) debugFinish();  // don't lose a log in progress
  endDrag();
  if (gCurveDirty) curveSave();
  videoQuit();
  Shell_NotifyIconW(NIM_DELETE, &gNid);
  audioTrayRemove();
  padTrayRemove();
  DestroyWindow(gWnd);
}


// Settings toggled from the tray menu (defined with their features further down).
static bool gSteamModes, gSteamGpu, gSteamLearn, gVideoBacklight, gGamepadBacklight, gPlexAudio;
static volatile bool gPlexScan, gPlexIcon;
static bool gCmfGameLag;
static bool gTrayAudio = true;  // settings.yaml: deviceTrayIconsAudioDevice
static bool gTrayPad = true;    // settings.yaml: deviceTrayIconsGamepad
static void audioTrayUpdate(void);
static void padCheck(void);
static void steamUpdate(void);
static void videoUpdate(void);
static void gamepadUpdate(void);
static void plexUpdate(void);
static void mpvUpdate(void);
static void iconsUpdate(void);
static bool plexDarkBar(void);
static void plexDarkBarToggle(void);
static void cmfGameUpdate(void);




// Menu items: a header (dimmed text), a line of information and an on/off item.
static void addHeader(HMENU menu, const wchar_t *text) { AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, text); }

// A line of information under a header (a device's battery): normal text, so an ordinary
// item (a disabled one is dimmed in themed menus); clicking it only closes the menu (command 0).
static void addInfo(HMENU menu, const wchar_t *text) { AppendMenuW(menu, MF_STRING, 0, text); }

static void addToggle(HMENU menu, UINT id, bool on, const wchar_t *text) {
  AppendMenuW(menu, MF_STRING | (on ? MF_CHECKED : 0), id, text);
}

// ---------------------------------------------------------------- tray menu tooltips
// Windows menus have no tooltips of their own: when an item has been selected (hovered, or
// reached with the arrow keys) for a moment, a tooltip window is shown beside it.

// What each item does: shown as its tooltip, and above its setting in settings.yaml.
static const char *tipText(UINT id) {
  switch (id) {
    case ID_ABOUT: return "Open Win-Helper's readme on GitHub.";
    case ID_STARTUP: return "Start Win-Helper when you sign in to Windows.";
    case ID_ADMIN: return "Win-Helper is running without admin rights, so remaps and three-finger drag don't work in apps that run as administrator. This asks for admin rights once.";
    case ID_AUTOUPDATE: return "Shortly after Win-Helper starts, check GitHub for a newer version and offer to install it.";
    case ID_DRAG: return "On Precision Touchpads: put three fingers down and move to drag, as if holding the left button.";
    case ID_STEAM_WIN: return "When Steam's main window comes back maximized but bigger than the screen, un-maximize and maximize it again. Once each time it opens.";
    case ID_WIFI: return "When the WiFi card disappears, or WiFi doesn't reconnect after a drop, scan for hardware changes (like Device Manager's button) to get it back.";
    case ID_TP_OPEN: return "Open Windows' touchpad settings (Settings > Bluetooth & devices > Touchpad).";
    case ID_RELEARN: return "Forget the learned pointer speed and learn it again while you move one finger normally.";
    case ID_WINCTRL: return "Both Windows keys work as Ctrl, like Cmd on a Mac: Win+C copies, Win+V pastes. Left Alt+W gives you the Windows key.";
    case ID_ALTCLICK: return "Alt+left-click gives a right-click, and a three-finger drag started with Alt held is a right-button drag.";
    case ID_VIDEO: return "Off while a video plays in fullscreen. Back on when you pause, leave fullscreen or switch window.";
    case ID_GAMEPAD: return "Off while a Steam game's window is in front and a gamepad is connected.";
    case ID_STEAM_GPU: return "While a Steam window is open and the power brick is plugged in, the GPU is turned on (Standard), so it's ready for games. Back to Eco after Steam closes.";
    case ID_STEAM: return "Turbo (or the game's own mode) while a Steam game is running. The mode you had comes back when it ends.";
    case ID_STEAM_LEARN: return "When you switch modes during a Steam game, the game gets that mode from then on.";
    case ID_PLEXAUDIO: return "Plex keeps the audio stream open while paused, so Bluetooth audio devices stay connected and audio stays in sync.";
    case ID_PLEXSCAN: return "When files in a library's folder are added, removed or renamed, Plex scans that folder once they're complete.";
    case ID_PLEXDARK: return "The Plex app gets a dark gray title bar instead of its light one. Windows 11 only.";
    case ID_PLEXICON: return "The Plex app's windows and shortcuts get Win-Helper's Plex icon.";
    case ID_TRAY_AUDIO: return "A tray icon with the battery and controls of connected Nothing/CMF earphones.";
    case ID_TRAY_PAD: return "A tray icon with the battery of a connected wireless Xbox controller.";
    case ID_CMF_GAMELAG: return "Low lag mode while a Steam game is running, so sound keeps up better with the picture. Off again when it ends.";
    case ID_EDIT_REMAPS: return "Open key-remaps.yaml: key combinations that send other keys. Changes apply when you save.";
    case ID_EDIT_MODES: return "Open g-helper-game-modes.yaml: Steam games' own G-Helper modes. Changes apply when you save.";
    case ID_UPDATE: return "Check GitHub for a newer version of Win-Helper, or install the one that was found.";
    case ID_DEBUG: return "Log what Win-Helper does. When you finish (or press Esc), the log is saved to your desktop.";
    case ID_QUIT: return "Close Win-Helper until you start it again.";
    case ID_CMF_ANC: return "Noise cancellation on, or noise control off.";
    case ID_CMF_LAG: return "Lower audio latency, so sound keeps up better with the picture.";
  }
  return NULL;
}

static const wchar_t *menuTip(UINT id) {
  static wchar_t text[400];
  const char *t = tipText(id);
  if (!t || !MultiByteToWideChar(CP_UTF8, 0, t, -1, text, 400)) return NULL;
  return text;
}

static void launchAsUser(const wchar_t *exe);
static HWND gTip;
static TOOLINFOW gTipInfo;
static const wchar_t *gTipText;
static RECT gTipItem;  // the selected item, on screen

static void menuTipHide(void) {
  KillTimer(gWnd, TIMER_MENU_TIP);
  if (gTip) SendMessageW(gTip, TTM_TRACKACTIVATE, FALSE, (LPARAM)&gTipInfo);
}

// WM_MENUSELECT: a new item is selected, or the menu closed.
static void menuTipSelect(WPARAM wp, LPARAM lp) {
  menuTipHide();
  HMENU m = (HMENU)lp;
  UINT id = LOWORD(wp), flags = HIWORD(wp);
  if (!m || flags == 0xFFFF || (flags & MF_POPUP)) return;
  const wchar_t *text = menuTip(id);
  if (!text) return;
  int n = GetMenuItemCount(m);
  for (int i = 0; i < n; i++) {
    if (GetMenuItemID(m, i) != id) continue;
    if (!GetMenuItemRect(NULL, m, i, &gTipItem)) return;
    gTipText = text;
    SetTimer(gWnd, TIMER_MENU_TIP, 600, NULL);
    return;
  }
}

static void menuTipShow(void) {
  KillTimer(gWnd, TIMER_MENU_TIP);
  if (!gTip) {
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_WIN95_CLASSES };  // the tooltip window class
    InitCommonControlsEx(&icc);
    gTip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                           0, 0, 0, 0, gWnd, NULL, GetModuleHandleW(NULL), NULL);
    if (!gTip) return;
    gTipInfo.cbSize = sizeof gTipInfo;
    gTipInfo.uFlags = TTF_TRACK | TTF_ABSOLUTE;
    gTipInfo.hwnd = gWnd;
    gTipInfo.uId = 1;
    gTipInfo.lpszText = (LPWSTR)L"";
    SendMessageW(gTip, TTM_ADDTOOLW, 0, (LPARAM)&gTipInfo);
    SendMessageW(gTip, TTM_SETMAXTIPWIDTH, 0, MulDiv(320, GetDpiForSystem(), 96));  // wraps longer texts
  }
  gTipInfo.lpszText = (LPWSTR)gTipText;
  SendMessageW(gTip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&gTipInfo);
  // Beside the menu, to the right of the item, or to the left if it doesn't fit on that screen.
  LRESULT size = SendMessageW(gTip, TTM_GETBUBBLESIZE, 0, (LPARAM)&gTipInfo);
  int w = LOWORD(size), h = HIWORD(size), gap = MulDiv(4, GetDpiForSystem(), 96);
  MONITORINFO mi = { 0 };
  mi.cbSize = sizeof mi;
  GetMonitorInfoW(MonitorFromRect(&gTipItem, MONITOR_DEFAULTTONEAREST), &mi);
  int x = gTipItem.right + gap, y = gTipItem.top;
  if (x + w > mi.rcWork.right) x = gTipItem.left - gap - w;
  if (x < mi.rcWork.left) x = mi.rcWork.left;
  if (y + h > mi.rcWork.bottom) y = mi.rcWork.bottom - h;
  SendMessageW(gTip, TTM_TRACKPOSITION, 0, MAKELPARAM(x, y));
  SendMessageW(gTip, TTM_TRACKACTIVATE, TRUE, (LPARAM)&gTipInfo);
  SetWindowPos(gTip, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);  // above the menu
}

// ---------------------------------------------------------------- Windows' touchpad settings
// Three-finger drag needs Windows' own three-finger swipes and taps set to Nothing, and its
// "Tap twice and drag to multi-select" off. Checked when Win-Helper starts with three-finger
// drag on, and whenever it's turned on. If one is in
// the way, the user is asked whether to change them; they're then read back, and if one is
// still in the way (or the answer was no), a notification says what to change, and a click
// on it opens Windows' touchpad settings.

static bool gTpAsking;        // the question is showing

#define TP_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad"
#define TP_SPI_GET 0x00AE  // SPI_GETTOUCHPADPARAMETERS (Windows 11 24H2)
#define TP_SPI_SET 0x00AF  // SPI_SETTOUCHPADPARAMETERS
typedef struct {  // TOUCHPAD_PARAMETERS, version 1, with its bit fields as whole words
  UINT versionNumber, maxSupportedContacts, legacyTouchpadFeatures;
  UINT flags1;    // bit 0: touchpadPresent
  UINT flags2;    // bit 3: tapAndDragEnabled
  UINT sensitivityLevel, cursorSpeed, feedbackIntensity, clickForceSensitivity, rightClickZoneWidth, rightClickZoneHeight;
} TouchpadParams;

static bool tpParams(TouchpadParams *p) {  // false before Windows 11 24H2
  memset(p, 0, sizeof *p);
  p->versionNumber = 1;
  return SystemParametersInfoW(TP_SPI_GET, sizeof *p, p, 0) != 0;
}

static DWORD tpReg(const wchar_t *name, DWORD missing) {
  DWORD v, size = sizeof v;
  if (RegGetValueW(HKEY_CURRENT_USER, TP_KEY, name, RRF_RT_REG_DWORD, NULL, &v, &size) != ERROR_SUCCESS) return missing;
  return v;
}

static void tpRegZero(const wchar_t *name) {
  DWORD zero = 0;
  LSTATUS r = RegSetKeyValueW(HKEY_CURRENT_USER, TP_KEY, name, REG_DWORD, &zero, sizeof zero);
  LOG("touchpad settings: %ls = 0 (%ld)\n", name, (long)r);
}

static bool tpPresent(void) {  // a Precision Touchpad
  TouchpadParams p;
  if (tpParams(&p)) return p.flags1 & 1;
  bool found = false;
  UINT count = 0;
  if (GetRawInputDeviceList(NULL, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || !count) return false;
  RAWINPUTDEVICELIST *list = malloc(count * sizeof *list);
  if (!list) return false;
  UINT n = GetRawInputDeviceList(list, &count, sizeof *list);
  for (UINT i = 0; i < n && n != (UINT)-1 && !found; i++) {
    if (list[i].dwType != RIM_TYPEHID) continue;
    RID_DEVICE_INFO info = { .cbSize = sizeof info };
    UINT size = sizeof info;
    found = GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &size) != (UINT)-1 &&
            info.hid.usUsagePage == PAGE_DIGITIZER && info.hid.usUsage == USAGE_TOUCHPAD;
  }
  free(list);
  return found;
}

typedef struct { bool swipes, taps, tapDrag; } TpState;  // true: in the way

// Windows' defaults (no value yet) are "Switch apps" and "Open search": in the way.
static TpState tpRead(void) {
  TpState s;
  s.swipes = tpReg(L"ThreeFingerSlideEnabled", 1) != 0;
  s.taps = tpReg(L"ThreeFingerTapEnabled", 1) != 0;
  TouchpadParams p;
  if (tpParams(&p)) s.tapDrag = (p.flags2 >> 3) & 1;
  else s.tapDrag = tpReg(L"TapAndDrag", 0) != 0;
  return s;
}

static void tpInstructions(void) {
  trayNotify(L"Three-finger drag", L"Set three-finger swipes and taps to Nothing, and turn off Tap twice and drag to "
                                   L"multi-select, in Windows' touchpad settings. Click here to open them.");
  gTpClickOpens = true;
}

static HRESULT CALLBACK tpDialogEvent(HWND w, UINT msg, WPARAM wp, LPARAM lp, LONG_PTR data) {
  (void)wp; (void)lp; (void)data;
  if (msg == TDN_CREATED) {  // in front, though it comes from the tray
    SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetForegroundWindow(w);
  }
  return S_OK;
}

static DWORD WINAPI tpAskThread(void *arg) {  // its own thread: Win-Helper keeps working meanwhile
  wchar_t *text = arg;
  TASKDIALOG_BUTTON buttons[] = { { IDYES, L"Yes" }, { IDNO, L"No" } };
  TASKDIALOGCONFIG c = { 0 };
  c.cbSize = sizeof c;
  c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION;
  c.pszWindowTitle = L"Win-Helper";
  c.pszMainInstruction = L"Three-finger drag";
  c.pszContent = text;
  c.cButtons = 2;
  c.pButtons = buttons;
  c.nDefaultButton = IDYES;
  c.pfCallback = tpDialogEvent;
  int button = IDNO;
  if (FAILED(TaskDialogIndirect(&c, &button, NULL, NULL)))
    button = MessageBoxW(NULL, text, L"Win-Helper", MB_YESNO | MB_TOPMOST | MB_SETFOREGROUND) == IDYES ? IDYES : IDNO;
  free(text);
  PostMessageW(gWnd, WM_TP_ANSWER, (WPARAM)button, 0);
  return 0;
}

static void tpCheck(void) {
  KillTimer(gWnd, TIMER_TP_CHECK);
  if (!gWnd || !gThreeFingerDrag || gTpAsking || !tpPresent()) return;
  TpState s = tpRead();
  LOG("touchpad settings: three-finger swipes %s, taps %s, tap twice and drag %s\n", s.swipes ? "on" : "off",
      s.taps ? "on" : "off", s.tapDrag ? "on" : "off");
  if (!s.swipes && !s.taps && !s.tapDrag) return;
  wchar_t *text = malloc(1024 * sizeof *text);
  if (!text) return;
  _snwprintf(text, 1024, L"Some Windows touchpad settings get in the way of three-finger drag:\n\n%ls%ls%ls\nChange them now?",
             s.swipes ? L"\x2022 Three-finger swipes: set to Nothing\n" : L"",
             s.taps ? L"\x2022 Three-finger taps: set to Nothing\n" : L"",
             s.tapDrag ? L"\x2022 Tap twice and drag to multi-select: turn off\n" : L"");
  gTpAsking = true;
  HANDLE t = CreateThread(NULL, 0, tpAskThread, text, 0, NULL);
  if (t) CloseHandle(t);
  else { gTpAsking = false; free(text); }
}

static void tpCheckSoon(void) { if (gWnd) SetTimer(gWnd, TIMER_TP_CHECK, 1500, NULL); }

static void tpAnswer(int button) {
  gTpAsking = false;
  if (button != IDYES) { tpInstructions(); return; }
  TpState s = tpRead();
  if (s.swipes) tpRegZero(L"ThreeFingerSlideEnabled");
  if (s.taps) tpRegZero(L"ThreeFingerTapEnabled");
  if (s.tapDrag) {
    TouchpadParams p;
    if (tpParams(&p)) {
      p.flags2 &= ~8u;
      BOOL ok = SystemParametersInfoW(TP_SPI_SET, sizeof p, &p, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
      LOG("touchpad settings: tap twice and drag off (%d)\n", ok);
    } else {
      tpRegZero(L"TapAndDrag");
    }
  }
  SetTimer(gWnd, TIMER_TP_VERIFY, 1000, NULL);
}

static void tpVerify(void) {
  KillTimer(gWnd, TIMER_TP_VERIFY);
  TpState s = tpRead();
  if (!s.swipes && !s.taps && !s.tapDrag) trayNotify(L"Three-finger drag", L"Windows' touchpad settings are changed for three-finger drag.");
  else tpInstructions();
}

// ---------------------------------------------------------------- WiFi
// Some computers lose their WiFi card when moved (a loose card or cable): it disappears from
// Windows, or stays listed but won't connect, until "Scan for hardware changes" in Device
// Manager. With wifiRescanWhenLost, Win-Helper does that scan itself:
//  - the card is gone (no WiFi interface) for 5 seconds: scan, and again after 10, 20 and 30
//    seconds if it's still gone. A notification says whether it came back.
//  - it was connected, dropped, and hasn't reconnected within 30 seconds with WiFi on: scan
//    (twice at most, a minute apart, until it's connected again). That's also what happens
//    out of range, so a notification only comes if the scan got it connected.
// Not while WiFi or the card is turned off, or just after starting or waking up.

static bool gWifiOn = true;    // settings.yaml: wifiRescanWhenLost
static HANDLE gWlan;           // the WLAN service
static bool gWifiHad;          // this computer has a WiFi card
static bool gWifiWasConnected; // connected since the last drop was dealt with
static ULONGLONG gWifiQuietUntil;              // just started or woke up: give WiFi time
static ULONGLONG gWifiLostAt, gWifiDropAt;     // the card gone / the connection dropped, since
static ULONGLONG gWifiNextScan;
static int gWifiLostScans, gWifiDropScans;
static ULONGLONG gWifiDropScannedAt;           // the last scan for a drop (to say if it helped)

static bool wifiName(const wchar_t *name) {
  return StrStrIW(name, L"Wi-Fi") || StrStrIW(name, L"WiFi") || StrStrIW(name, L"Wireless") ||
         StrStrIW(name, L"WLAN") || StrStrIW(name, L"802.11");
}

// The WiFi network adapters Windows knows (also ones not there right now). disabled: one is
// turned off in Device Manager or Network Connections.
static bool wifiAdapters(bool *disabled) {
  *disabled = false;
  HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_NET, NULL, NULL, 0);
  if (set == INVALID_HANDLE_VALUE) return false;
  bool any = false;
  SP_DEVINFO_DATA d = { .cbSize = sizeof d };
  for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); i++) {
    wchar_t name[256];
    if (!SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_DEVICEDESC, NULL, (BYTE *)name, sizeof name, NULL)) continue;
    if (!wifiName(name)) continue;
    any = true;
    ULONG status, problem;
    if (CM_Get_DevNode_Status(&status, &problem, d.DevInst, 0) == CR_SUCCESS && (status & DN_HAS_PROBLEM) &&
        problem == CM_PROB_DISABLED)
      *disabled = true;
  }
  SetupDiDestroyDeviceInfoList(set);
  return any;
}

// "Scan for hardware changes".
static void wifiRescan(const char *why) {
  DEVINST root;
  CONFIGRET r = CM_Locate_DevNodeW(&root, NULL, CM_LOCATE_DEVNODE_NORMAL);
  if (r == CR_SUCCESS) r = CM_Reenumerate_DevNode(root, 0);
  LOG("WiFi: %s: scanning for hardware changes (%lu)\n", why, (unsigned long)r);
}

// The WiFi interfaces' state: -1 none, 0 not connected, 1 connected. radioOn: WiFi is on.
static int wifiState(bool *radioOn) {
  *radioOn = false;
  if (!gWlan) {
    DWORD version;
    if (WlanOpenHandle(2, NULL, &version, &gWlan) != ERROR_SUCCESS) { gWlan = NULL; return -2; }  // no WLAN service (yet)
  }
  WLAN_INTERFACE_INFO_LIST *list = NULL;
  if (WlanEnumInterfaces(gWlan, NULL, &list) != ERROR_SUCCESS) {
    WlanCloseHandle(gWlan, NULL);
    gWlan = NULL;
    return -2;
  }
  int state = list->dwNumberOfItems ? 0 : -1;
  for (DWORD i = 0; i < list->dwNumberOfItems; i++) {
    WLAN_INTERFACE_INFO *info = &list->InterfaceInfo[i];
    if (info->isState == wlan_interface_state_connected) state = 1;
    WLAN_RADIO_STATE *radio = NULL;
    DWORD size = 0;
    if (WlanQueryInterface(gWlan, &info->InterfaceGuid, wlan_intf_opcode_radio_state, NULL, &size, (void **)&radio, NULL) ==
        ERROR_SUCCESS && radio) {
      for (DWORD k = 0; k < radio->dwNumberOfPhys; k++)
        if (radio->PhyRadioState[k].dot11SoftwareRadioState == dot11_radio_state_on &&
            radio->PhyRadioState[k].dot11HardwareRadioState == dot11_radio_state_on)
          *radioOn = true;
      WlanFreeMemory(radio);
    } else {
      *radioOn = true;  // (unknown: assume on)
    }
  }
  WlanFreeMemory(list);
  return state;
}

static void wifiCheck(void) {  // every 5 seconds, and when devices change
  if (!gWifiOn) return;
  ULONGLONG now = GetTickCount64();
  bool radioOn;
  int state = wifiState(&radioOn);
  if (state == -2) return;  // the WLAN service isn't answering: nothing to go by
  if (state >= 0) {
    gWifiHad = true;
    if (gWifiLostAt) {  // it was gone
      LOG("WiFi: the card is back\n");
      if (gWifiLostScans) trayNotify(L"WiFi", L"The WiFi card was lost. A hardware scan found it again.");
      gWifiLostAt = 0;
      gWifiLostScans = 0;
    }
  }
  if (state == 1) {
    if (gWifiDropScannedAt && now - gWifiDropScannedAt < 90000) {
      LOG("WiFi: connected again after a hardware scan\n");
      trayNotify(L"WiFi", L"WiFi stopped connecting. A hardware scan got it connected again.");
    }
    gWifiWasConnected = true;
    gWifiDropAt = gWifiDropScannedAt = 0;
    gWifiDropScans = 0;
    return;
  }
  if (now < gWifiQuietUntil) return;
  if (state == -1) {  // no WiFi interface
    bool disabled;
    if (!wifiAdapters(&disabled) && !gWifiHad) return;  // no WiFi card on this computer
    gWifiHad = true;
    if (disabled) { gWifiLostAt = 0; return; }  // turned off on purpose
    if (!gWifiLostAt) { gWifiLostAt = now; gWifiNextScan = now + 5000; LOG("WiFi: the card is gone\n"); return; }
    if (now < gWifiNextScan || gWifiLostScans >= 4) return;
    wifiRescan("the card is gone");
    gWifiLostScans++;
    gWifiNextScan = now + 10000 * (ULONGLONG)gWifiLostScans;
    if (gWifiLostScans == 4) LOG("WiFi: 4 scans; a last look in a while\n");
    return;
  }
  // There, not connected.
  if (!radioOn || !gWifiWasConnected) { gWifiDropAt = 0; return; }  // WiFi off, or never connected yet
  if (!gWifiDropAt) { gWifiDropAt = now; gWifiNextScan = now + 30000; LOG("WiFi: disconnected\n"); return; }
  if (now < gWifiNextScan) return;
  if (gWifiDropScans >= 2) { gWifiWasConnected = false; gWifiDropAt = 0; return; }  // (out of range, probably)
  wifiRescan("not reconnecting");
  gWifiDropScans++;
  gWifiDropScannedAt = now;
  gWifiNextScan = now + 60000;
}

// Still gone after all the scans: say so, once (from the timer, after the last scan's wait).
static void wifiLostCheck(void) {
  if (gWifiOn && gWifiLostAt && gWifiLostScans >= 4 && GetTickCount64() >= gWifiNextScan) {
    gWifiLostScans++;  // (5: said)
    trayNotify(L"WiFi card lost", L"Hardware scans didn't bring the WiFi card back. Restarting the computer usually does.");
  }
}

static void wifiStart(void) {  // starting, waking up, or turned on
  gWifiQuietUntil = GetTickCount64() + 30000;
  gWifiLostAt = gWifiDropAt = gWifiDropScannedAt = 0;
  gWifiLostScans = gWifiDropScans = 0;
  if (gWnd) {
    if (gWifiOn) SetTimer(gWnd, TIMER_WIFI, 5000, NULL);
    else KillTimer(gWnd, TIMER_WIFI);
  }
}

static void showTrayMenu(void) {
  POINT p;
  GetCursorPos(&p);
  HMENU menu = CreatePopupMenu(), settings = menu;  // the settings are in the menu itself
  wchar_t status[96];
  int learned = learnedBins();
  if (learned == 0) _snwprintf(status, 96, L"Pointer speed: learning, move one finger normally");
  else _snwprintf(status, 96, L"Pointer speed: %d of %d speed ranges learned", learned, LEARN_BINS);
  wchar_t title[48];
  _snwprintf(title, 48, L"Win-Helper v%hs", APP_VERSION_STR);
  wchar_t install[64];
  _snwprintf(install, 64, L"Install Win-Helper %hs", gPendingTag[0] == 'v' ? gPendingTag + 1 : gPendingTag);

  // The menu: the settings (what settings.yaml holds, in its order, every section always),
  // then the rest. The devices' controls are in the audio icon's menu.
  addHeader(menu, title);
  AppendMenuW(menu, MF_STRING, ID_ABOUT, L"About");
  AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
  addHeader(settings, L"General");
  addToggle(settings, ID_STARTUP, gRunAtStartup, L"Run at startup");
  if (!isElevated()) AppendMenuW(settings, MF_STRING, ID_ADMIN, L"Run as administrator");  // (the admin prompt was declined)
  addToggle(settings, ID_AUTOUPDATE, gCheckUpdates, L"Check for updates on start");
  AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  {  // every section always shows, so anything can be set before it's there
    addHeader(settings, L"Touchpad");
    addToggle(settings, ID_DRAG, gThreeFingerDrag, L"Three-finger drag");
    if (gThreeFingerDrag) {
      if (learned < LEARN_BINS) addHeader(settings, status);  // pointer speed, until it's all learned
      AppendMenuW(settings, MF_STRING, ID_RELEARN, L"Relearn pointer speed");
    }
    AppendMenuW(settings, MF_STRING, ID_TP_OPEN, L"Edit touchpad settings");  // also while it's off
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  }
  addHeader(settings, L"Keyboard");
  addToggle(settings, ID_WINCTRL, gWinAsCtrl, L"Windows keys as Ctrl");
  addToggle(settings, ID_ALTCLICK, gAltClick, L"Alt+left-click as right-click");
  AppendMenuW(settings, MF_STRING, ID_EDIT_REMAPS, L"Edit key remaps");
  AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  {
    addHeader(settings, L"Keyboard backlight");
    addToggle(settings, ID_VIDEO, gVideoBacklight, L"Off during fullscreen videos");
    addToggle(settings, ID_GAMEPAD, gGamepadBacklight, L"Off during gamepad games");
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  }
  {
    addHeader(settings, L"G-Helper");
    addToggle(settings, ID_STEAM_GPU, gSteamGpu, L"Enable GPU while Steam is open");
    addToggle(settings, ID_STEAM, gSteamModes, L"Change modes for Steam games");
    addToggle(settings, ID_STEAM_LEARN, gSteamLearn, L"Remember mode of Steam games");
    AppendMenuW(settings, MF_STRING, ID_EDIT_MODES, L"Edit game modes");
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  }
  {
    addHeader(settings, L"Steam");
    addToggle(settings, ID_STEAM_WIN, gSwOn, L"Fix oversized maximized window");
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  }
  {
    addHeader(settings, L"Plex");
    addToggle(settings, ID_PLEXAUDIO, gPlexAudio, L"Keep audio open while paused");
    addToggle(settings, ID_PLEXSCAN, gPlexScan, L"Scan libraries on file changes");
    addToggle(settings, ID_PLEXDARK, plexDarkBar(), L"Dark title bar");
    addToggle(settings, ID_PLEXICON, gPlexIcon, L"Custom icon");
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  }
  {
    addHeader(settings, L"Nothing/CMF earphones");
    addToggle(settings, ID_CMF_GAMELAG, gCmfGameLag, L"Low lag mode in Steam games");
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  }
  {
    addHeader(settings, L"Device tray icons");
    addToggle(settings, ID_TRAY_AUDIO, gTrayAudio, L"Audio device");
    addToggle(settings, ID_TRAY_PAD, gTrayPad, L"Gamepad");
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  }
  {
    addHeader(settings, L"WiFi");
    addToggle(settings, ID_WIFI, gWifiOn, L"Rescan hardware when WiFi is lost");
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
  }
  AppendMenuW(menu, MF_STRING | (gUpdateBusy ? MF_GRAYED : 0), ID_UPDATE,
              gPendingTag[0] ? install : gUpdateBusy ? L"Checking for updates..." : L"Check for updates");
  AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
  AppendMenuW(menu, MF_STRING, ID_DEBUG, gDebugOn ? L"Finish debug mode (Esc, saves log to desktop)" : L"Start debug mode");
  AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
  AppendMenuW(menu, MF_STRING, ID_QUIT, L"Quit");

  SetForegroundWindow(gWnd);
  int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, gWnd, NULL);  // (notifies: tooltips)
  menuTipHide();
  PostMessageW(gWnd, WM_NULL, 0, 0);
  DestroyMenu(menu);
  if (cmd == ID_ABOUT) launchAsUser(L"https://github.com/adamakesson/win-helper#readme");  // (the browser without admin rights)
  if (cmd == ID_RELEARN) { curveClear(); curveSave(); }
  if (cmd == ID_STARTUP) toggleSetting(&gRunAtStartup);
  if (cmd == ID_ADMIN) {  // after a declined admin prompt: ask again
    setInstallDeclined(false);
    gRunAsAdmin = true;
    applyStartup();
  }
  if (cmd == ID_AUTOUPDATE) {
    gCheckUpdates = !gCheckUpdates;
    settingsSetBool("checkForUpdatesOnStart", gCheckUpdates);
  }
  // Setting toggles: applied now and written to settings.yaml (only that value changes).
  if (cmd == ID_DRAG) {
    gThreeFingerDrag = !gThreeFingerDrag;  // the learned pointer speeds are kept either way
    if (!gThreeFingerDrag) PostMessageW(gWnd, WM_CANCEL_DRAG, 0, 0);
    settingsSetBool("touchpadThreeFingerDrag", gThreeFingerDrag);
    if (gThreeFingerDrag) tpCheckSoon();
  }
  if (cmd == ID_TP_OPEN) launchAsUser(L"ms-settings:devices-touchpad");
  if (cmd == ID_ALTCLICK) { gAltClick = !gAltClick; settingsSetBool("keyboardAltLeftClickAsRightClick", gAltClick); }
  if (cmd == ID_WINCTRL) { gWinAsCtrl = !gWinAsCtrl; settingsSetBool("keyboardWindowsKeysAsCtrl", gWinAsCtrl); }
  if (cmd == ID_VIDEO) {
    gVideoBacklight = !gVideoBacklight;
    settingsSetBool("keyboardBacklightOffOnFullscreenVideoPlayback", gVideoBacklight);
    videoUpdate();
  }
  if (cmd == ID_GAMEPAD) {
    gGamepadBacklight = !gGamepadBacklight;
    settingsSetBool("keyboardBacklightOffForGamepadGames", gGamepadBacklight);
    gamepadUpdate();
  }
  if (cmd == ID_PLEXDARK) plexDarkBarToggle();
  if (cmd == ID_PLEXICON) { gPlexIcon = !gPlexIcon; settingsSetBool("plexAppIcon", gPlexIcon); iconsUpdate(); }
  if (cmd == ID_PLEXAUDIO) { gPlexAudio = !gPlexAudio; settingsSetBool("plexKeepAudioOpenWhilePaused", gPlexAudio); mpvUpdate(); }
  if (cmd == ID_PLEXSCAN) { gPlexScan = !gPlexScan; settingsSetBool("plexScanOnFileChanges", gPlexScan); plexUpdate(); }
  if (cmd == ID_STEAM_GPU) { gSteamGpu = !gSteamGpu; settingsSetBool("gHelperEnableGpuWhileSteamOpen", gSteamGpu); steamUpdate(); }
  if (cmd == ID_STEAM_LEARN) { gSteamLearn = !gSteamLearn; settingsSetBool("gHelperRememberModesOfSteamGames", gSteamLearn); }
  if (cmd == ID_STEAM) { gSteamModes = !gSteamModes; settingsSetBool("gHelperChangeModesForSteamGames", gSteamModes); steamUpdate(); }
  if (cmd == ID_CMF_GAMELAG) {
    gCmfGameLag = !gCmfGameLag;
    settingsSetBool("nothingEarphonesLowLagInSteamGames", gCmfGameLag);
    cmfGameUpdate();
  }
  if (cmd == ID_TRAY_AUDIO) { gTrayAudio = !gTrayAudio; settingsSetBool("deviceTrayIconsAudioDevice", gTrayAudio); audioTrayUpdate(); }
  if (cmd == ID_STEAM_WIN) { gSwOn = !gSwOn; settingsSetBool("steamFixOversizedWindow", gSwOn); swStart(); }
  if (cmd == ID_WIFI) { gWifiOn = !gWifiOn; settingsSetBool("wifiRescanWhenLost", gWifiOn); wifiStart(); }
  if (cmd == ID_TRAY_PAD) { gTrayPad = !gTrayPad; settingsSetBool("deviceTrayIconsGamepad", gTrayPad); padCheck(); }
  if (cmd == ID_EDIT_REMAPS) listEdit(true);
  if (cmd == ID_EDIT_MODES) listEdit(false);
  if (cmd == ID_UPDATE) { if (gPendingTag[0]) updateInstallPending(); else updateCheck(false); }
  if (cmd == ID_DEBUG) { if (gDebugOn) debugFinish(); else debugStart(); }
  if (cmd == ID_QUIT) quit();
}

// ---------------------------------------------------------------- start menu & elevation

static void ensureStartMenuShortcut(void) {
  wchar_t exe[MAX_PATH], dir[MAX_PATH], lnk[MAX_PATH];
  if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return;
  const wchar_t *appData = _wgetenv(L"APPDATA");
  if (!appData) return;
  _snwprintf(lnk, MAX_PATH, L"%ls\\Microsoft\\Windows\\Start Menu\\Programs\\Win-Helper.lnk", appData);
  wcscpy(dir, exe);
  wchar_t *slash = wcsrchr(dir, L'\\');
  if (slash) *slash = 0;

  if (FAILED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) return;
  IShellLinkW *link;
  if (SUCCEEDED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link))) {
    IPersistFile *file;
    if (SUCCEEDED(IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&file))) {
      wchar_t current[MAX_PATH] = L"";
      if (SUCCEEDED(IPersistFile_Load(file, lnk, STGM_READ)))
        IShellLinkW_GetPath(link, current, MAX_PATH, NULL, SLGP_RAWPATH);
      if (_wcsicmp(current, exe) != 0) {  // missing, or the exe has moved
        IShellLinkW_SetPath(link, exe);
        IShellLinkW_SetWorkingDirectory(link, dir);
        IShellLinkW_SetDescription(link, L"Three-finger drag, keyboard shortcuts and other tweaks");
        IShellLinkW_SetIconLocation(link, exe, 0);
        IPersistFile_Save(file, lnk, TRUE);
      }
      IPersistFile_Release(file);
    }
    IShellLinkW_Release(link);
  }
  CoUninitialize();
}

static bool isElevated(void) {
  HANDLE token;
  TOKEN_ELEVATION e = { 0 };
  DWORD size;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  GetTokenInformation(token, TokenElevation, &e, sizeof e, &size);
  CloseHandle(token);
  return e.TokenIsElevated != 0;
}

static DWORD runHidden(const wchar_t *args) {
  wchar_t cmd[1024];
  _snwprintf(cmd, 1024, L"schtasks.exe %ls", args);
  STARTUPINFOW si = { .cb = sizeof si };
  PROCESS_INFORMATION pi;
  if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return 1;
  WaitForSingleObject(pi.hProcess, 15000);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return code;
}

static bool exePath(wchar_t *exe, wchar_t *dir) {
  if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return false;
  wcscpy(dir, exe);
  wchar_t *slash = wcsrchr(dir, L'\\');
  if (slash) *slash = 0;
  return true;
}

// Small state files in %APPDATA%\Win-Helper
static bool dataFile(wchar_t *path, const wchar_t *name) {
  const wchar_t *appData = _wgetenv(L"APPDATA");
  if (!appData) return false;
  _snwprintf(path, MAX_PATH, L"%ls\\Win-Helper", appData);
  CreateDirectoryW(path, NULL);
  _snwprintf(path, MAX_PATH, L"%ls\\Win-Helper\\%ls", appData, name);
  return true;
}

static bool writeUtf16(const wchar_t *path, const wchar_t *text) {
  FILE *f = _wfopen(path, L"wb");
  if (!f) return false;
  fwrite("\xFF\xFE", 1, 2, f);
  size_t n = wcslen(text);
  bool ok = fwrite(text, sizeof(wchar_t), n, f) == n;
  fclose(f);
  return ok;
}

// task.txt records what the startup task was registered for ("<exe>|<at startup 0/1>"),
// so it is only re-registered (which needs admin rights) when something changed.
static bool taskMarkerMatches(const wchar_t *exe, bool startup) {
  wchar_t path[MAX_PATH], buf[MAX_PATH + 8] = { 0 }, want[MAX_PATH + 8];
  if (!dataFile(path, L"task.txt")) return false;
  FILE *f = _wfopen(path, L"rb");
  if (!f) return false;
  BYTE bom[2];
  size_t ok = fread(bom, 1, 2, f);
  size_t n = ok == 2 ? fread(buf, sizeof(wchar_t), MAX_PATH + 7, f) : 0;
  fclose(f);
  buf[n] = 0;
  _snwprintf(want, MAX_PATH + 8, L"%ls|%d", exe, startup ? 1 : 0);
  return _wcsicmp(buf, want) == 0;
}

static void setTaskMarker(const wchar_t *exe, bool startup) {
  wchar_t path[MAX_PATH], text[MAX_PATH + 8];
  if (!dataFile(path, L"task.txt")) return;
  if (!exe) { DeleteFileW(path); return; }
  _snwprintf(text, MAX_PATH + 8, L"%ls|%d", exe, startup ? 1 : 0);
  writeUtf16(path, text);
}

// install-declined: the UAC prompt to install was answered No; don't ask on every start.
static bool installDeclined(void) {
  wchar_t path[MAX_PATH];
  return dataFile(path, L"install-declined") && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static void setInstallDeclined(bool declined) {
  wchar_t path[MAX_PATH];
  if (!dataFile(path, L"install-declined")) return;
  if (declined) writeUtf16(path, L"Delete this file to be offered the install again.");
  else DeleteFileW(path);
}

// Starting at login without admin rights: the usual per-user "Run" registry entry.
static void setRunEntry(const wchar_t *exe) {
  const wchar_t *key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
  if (!exe) { RegDeleteKeyValueW(HKEY_CURRENT_USER, key, L"Win-Helper"); return; }
  wchar_t cmd[MAX_PATH + 4];
  _snwprintf(cmd, MAX_PATH + 4, L"\"%ls\"", exe);
  RegSetKeyValueW(HKEY_CURRENT_USER, key, L"Win-Helper", REG_SZ, cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
}

static void xmlEscape(const wchar_t *in, wchar_t *out, size_t n) {
  size_t o = 0;
  for (; *in && o + 6 < n; in++) {
    const wchar_t *r = *in == L'&' ? L"&amp;" : *in == L'<' ? L"&lt;" : *in == L'>' ? L"&gt;" : NULL;
    if (r) { wcscpy(out + o, r); o += wcslen(r); }
    else out[o++] = *in;
  }
  out[o] = 0;
}

// Where the installed copy lives: C:\Program Files\Win-Helper\win-helper.exe
static bool installedPath(wchar_t *path, wchar_t *dir) {
  const wchar_t *pf = _wgetenv(L"ProgramW6432");
  if (!pf) pf = _wgetenv(L"ProgramFiles");
  if (!pf) return false;
  _snwprintf(dir, MAX_PATH, L"%ls\\Win-Helper", pf);
  _snwprintf(path, MAX_PATH, L"%ls\\Win-Helper\\win-helper.exe", pf);
  return true;
}

static bool isInstalledCopy(void) {
  wchar_t exe[MAX_PATH], dir[MAX_PATH], target[MAX_PATH], targetDir[MAX_PATH];
  return exePath(exe, dir) && installedPath(target, targetDir) && _wcsicmp(exe, target) == 0;
}

// Closes running copies of Win-Helper except the one that asked for the install (skipPid).
// They may be elevated: their windows let this message through.
static HWND otherInstance(DWORD skipPid) {
  for (HWND w = NULL; (w = FindWindowExW(NULL, w, L"Win-HelperWindow", NULL)) != NULL;) {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != skipPid) return w;
  }
  return NULL;
}

static bool stopRunningInstance(DWORD skipPid) {
  HWND w = otherInstance(skipPid);
  if (!w) return true;
  if (!gQuitMsg) gQuitMsg = RegisterWindowMessageW(L"Win-HelperQuit");
  PostMessageW(w, gQuitMsg, 0, 0);
  for (int i = 0; i < 50; i++) {
    Sleep(100);
    if (!otherInstance(skipPid)) return true;
  }
  return false;
}

static bool taskExists(void) { return runHidden(L"/query /tn " TASK_NAME) == 0; }

static int deleteTask(void) {
  if (!taskExists()) return 0;
  return runHidden(L"/delete /tn " TASK_NAME L" /f") == 0 ? 0 : 1;
}

// Needs admin rights. Registers the "Win-Helper" task that starts exe with admin rights: at
// login if startup, otherwise only when started on demand (from the Start menu). Unlike a
// plain schtasks /create, the XML also lets it run on battery and without a time limit.
static int registerTask(const wchar_t *exe, const wchar_t *dir, bool startup, const wchar_t *user) {
  wchar_t eExe[MAX_PATH * 2], eDir[MAX_PATH * 2], eUser[512], fallback[512], trigger[700];
  if (!user || !*user) {
    const wchar_t *d = _wgetenv(L"USERDOMAIN"), *u = _wgetenv(L"USERNAME");
    if (!d || !u) return 1;
    _snwprintf(fallback, 512, L"%ls\\%ls", d, u);
    user = fallback;
  }
  xmlEscape(exe, eExe, MAX_PATH * 2);
  xmlEscape(dir, eDir, MAX_PATH * 2);
  xmlEscape(user, eUser, 512);
  if (startup) _snwprintf(trigger, 700, L"<LogonTrigger><Enabled>true</Enabled><UserId>%ls</UserId></LogonTrigger>", eUser);
  else trigger[0] = 0;

  static wchar_t xml[8192];
  _snwprintf(xml, 8192,
    L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
    L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
    L"  <RegistrationInfo><Description>Starts Win-Helper with admin rights, so it also works in admin windows.</Description></RegistrationInfo>\r\n"
    L"  <Triggers>%ls</Triggers>\r\n"
    L"  <Principals><Principal id=\"Author\"><UserId>%ls</UserId><LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal></Principals>\r\n"
    L"  <Settings>\r\n"
    L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
    L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
    L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
    L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
    L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
    L"    <Enabled>true</Enabled>\r\n"
    L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
    L"    <Priority>4</Priority>\r\n"
    L"  </Settings>\r\n"
    L"  <Actions Context=\"Author\"><Exec><Command>%ls</Command><WorkingDirectory>%ls</WorkingDirectory></Exec></Actions>\r\n"
    L"</Task>\r\n", trigger, eUser, eExe, eDir);

  wchar_t tmp[MAX_PATH], file[MAX_PATH], args[MAX_PATH + 64];
  GetTempPathW(MAX_PATH, tmp);
  _snwprintf(file, MAX_PATH, L"%lswin-helper-task.xml", tmp);
  if (!writeUtf16(file, xml)) return 1;
  _snwprintf(args, MAX_PATH + 64, L"/create /tn " TASK_NAME L" /xml \"%ls\" /f", file);
  DWORD code = runHidden(args);
  DeleteFileW(file);
  return code == 0 ? 0 : 1;
}

// Needs admin rights: makes the task match settings.yaml for the installed copy.
// The entry in Settings > Apps > Installed apps (needs admin rights).
static void registerUninstallEntry(const wchar_t *exe, const wchar_t *dir) {
  HKEY key;
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, UNINSTALL_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL) != ERROR_SUCCESS) return;
  wchar_t text[MAX_PATH + 32];
  #define SETSTR(name, value) RegSetValueExW(key, name, 0, REG_SZ, (const BYTE *)(value), (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)))
  SETSTR(L"DisplayName", L"Win-Helper");
  _snwprintf(text, MAX_PATH + 32, L"%hs", APP_VERSION_STR);
  SETSTR(L"DisplayVersion", text);
  SETSTR(L"Publisher", L"adamakesson");
  SETSTR(L"URLInfoAbout", L"https://github.com/adamakesson/win-helper");
  SETSTR(L"InstallLocation", dir);
  _snwprintf(text, MAX_PATH + 32, L"\"%ls\",0", exe);
  SETSTR(L"DisplayIcon", text);
  _snwprintf(text, MAX_PATH + 32, L"\"%ls\" --uninstall", exe);
  SETSTR(L"UninstallString", text);
  _snwprintf(text, MAX_PATH + 32, L"\"%ls\" --uninstall-now", exe);
  SETSTR(L"QuietUninstallString", text);
  #undef SETSTR
  DWORD one = 1, sizeKb = 0;
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (GetFileAttributesExW(exe, GetFileExInfoStandard, &a)) sizeKb = (a.nFileSizeLow + 1023) / 1024;
  RegSetValueExW(key, L"NoModify", 0, REG_DWORD, (const BYTE *)&one, sizeof one);
  RegSetValueExW(key, L"NoRepair", 0, REG_DWORD, (const BYTE *)&one, sizeof one);
  RegSetValueExW(key, L"EstimatedSize", 0, REG_DWORD, (const BYTE *)&sizeKb, sizeof sizeKb);
  RegCloseKey(key);
}

static int configureTask(const wchar_t *user) {
  wchar_t target[MAX_PATH], targetDir[MAX_PATH];
  if (!installedPath(target, targetDir)) return 1;
  settingsLoad(false);
  gRunAsAdmin = !installDeclined();
  return gRunAsAdmin ? registerTask(target, targetDir, gRunAtStartup, user) : deleteTask();
}

// Runs elevated (--install): copies this exe to Program Files (closing the running copy,
// which keeps it locked) and sets up the task as settings.yaml says.
static int installTask(const wchar_t *user, DWORD callerPid) {
  wchar_t exe[MAX_PATH], dir[MAX_PATH], target[MAX_PATH], targetDir[MAX_PATH], stream[MAX_PATH + 20];
  if (!exePath(exe, dir) || !installedPath(target, targetDir)) return 1;
  CreateDirectoryW(targetDir, NULL);
  if (_wcsicmp(exe, target) != 0) {
    stopRunningInstance(callerPid);
    bool copied = false;
    for (int i = 0; i < 40 && !copied; i++) {  // the previous copy may take a moment to exit
      copied = CopyFileW(exe, target, FALSE);
      if (!copied) Sleep(250);
    }
    if (!copied) return 2;
    // Drop the "downloaded from the internet" mark, so starting it never shows a warning.
    _snwprintf(stream, MAX_PATH + 20, L"%ls:Zone.Identifier", target);
    DeleteFileW(stream);
  }
  registerUninstallEntry(target, targetDir);
  return configureTask(user);
}

// Runs this exe with admin rights (UAC prompt unless already elevated) and waits for it.
// Returns its exit code, or -1 if it couldn't start (e.g. the UAC prompt was declined).
static int runElevated(const wchar_t *params) {
  wchar_t exe[MAX_PATH], dir[MAX_PATH];
  if (!exePath(exe, dir)) return -1;
  SHELLEXECUTEINFOW sei = { 0 };
  sei.cbSize = sizeof sei;
  sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
  sei.lpVerb = L"runas";
  sei.lpFile = exe;
  sei.lpParameters = params;
  sei.nShow = SW_HIDE;
  if (!ShellExecuteExW(&sei) || !sei.hProcess) return -1;
  WaitForSingleObject(sei.hProcess, 30000);
  DWORD code = 1;
  GetExitCodeProcess(sei.hProcess, &code);
  CloseHandle(sei.hProcess);
  return (int)code;
}

static void userParam(wchar_t *out, size_t n) {
  const wchar_t *d = _wgetenv(L"USERDOMAIN"), *u = _wgetenv(L"USERNAME");
  // Passed along in case the UAC prompt is answered with another admin account.
  if (d && u) _snwprintf(out, n, L"\"%ls\\%ls\"", d, u);
  else _snwprintf(out, n, L"\"\"");
}

// 0: done, -1: UAC prompt declined, other: failed
static int installViaUac(void) {
  wchar_t user[300], params[400], target[MAX_PATH], targetDir[MAX_PATH];
  userParam(user, 300);
  _snwprintf(params, 400, L"--install %ls %lu", user, GetCurrentProcessId());
  int code = runElevated(params);
  if (code != 0) return code;
  if (installedPath(target, targetDir)) setTaskMarker(gRunAsAdmin ? target : NULL, gRunAtStartup);
  setInstallDeclined(false);
  return 0;
}

static int configureViaUac(void) {
  wchar_t user[300], params[400], target[MAX_PATH], targetDir[MAX_PATH];
  userParam(user, 300);
  _snwprintf(params, 400, L"--configure %ls", user);
  int code = isElevated() ? configureTask(NULL) : runElevated(params);
  if (code == 0 && installedPath(target, targetDir)) setTaskMarker(gRunAsAdmin ? target : NULL, gRunAtStartup);
  return code;
}

// Shown by the installed copy right after installing, since nothing else is visible.
static void markJustInstalled(bool set) {
  wchar_t path[MAX_PATH];
  if (!dataFile(path, L"just-installed")) return;
  if (set) writeUtf16(path, L"");
  else DeleteFileW(path);
}

static bool justInstalled(void) {
  wchar_t path[MAX_PATH];
  return dataFile(path, L"just-installed") && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static bool startTask(void) { return runHidden(L"/run /tn " TASK_NAME) == 0; }

// Starts exe without admin rights, even from an elevated process: Explorer (which runs as
// the user) starts it on our behalf.
static void launchAsUser(const wchar_t *exe) {
  if (!isElevated()) { ShellExecuteW(NULL, L"open", exe, NULL, NULL, SW_SHOWNORMAL); return; }
  wchar_t args[MAX_PATH + 4];
  _snwprintf(args, MAX_PATH + 4, L"\"%ls\"", exe);
  ShellExecuteW(NULL, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL);
}

// Starts the installed copy the way settings.yaml says: through the task (admin rights,
// no prompt) or as the user.
static bool launchInstalled(void) {
  wchar_t target[MAX_PATH], targetDir[MAX_PATH];
  if (gRunAsAdmin && startTask()) return true;
  if (!installedPath(target, targetDir)) return false;
  launchAsUser(target);
  return true;
}

// Hands over to another instance of Win-Helper: this one quits once it has been started.
static void switchInstance(bool toTask, const wchar_t *exe) {
  if (gCurveDirty) curveSave();
  if (gMutex) { CloseHandle(gMutex); gMutex = NULL; }  // let the new instance start
  if (toTask) { if (!startTask()) return; }
  else launchAsUser(exe);
  quit();
}

// Makes Windows match runAtStartup (with admin rights, unless the admin prompt was declined),
// then makes sure this instance
// runs the way they say (switching to an admin or a non-admin instance if needed).
static void applyStartup(void) {
  wchar_t exe[MAX_PATH], dir[MAX_PATH], target[MAX_PATH], targetDir[MAX_PATH];
  if (!exePath(exe, dir) || !installedPath(target, targetDir)) return;
  bool installed = _wcsicmp(exe, target) == 0;
  LOG("startup settings: at startup %d, as admin %d (running %s, from %ls)\n", gRunAtStartup, gRunAsAdmin,
      isElevated() ? "as admin" : "without admin", exe);

  if (gRunAsAdmin) {
    setRunEntry(NULL);
    if (!installed || !taskMarkerMatches(target, gRunAtStartup) || !taskExists()) {
      int code = installed ? configureViaUac() : installViaUac();  // admin copies live in Program Files
      if (code == -1) {  // UAC prompt declined
        gRunAsAdmin = false;
        setInstallDeclined(true);
        setRunEntry(gRunAtStartup ? exe : NULL);
        trayNotify(L"Win-Helper runs without admin rights",
                   L"The admin prompt was declined. Tray icon > Run as administrator asks again.");
        return;
      }
      if (code != 0) {
        trayNotify(L"Win-Helper setup failed", L"The admin startup task couldn't be set up.");
        return;
      }
    }
    if (!isElevated() || !installed) switchInstance(true, NULL);
    else registerUninstallEntry(target, targetDir);
  } else {
    setRunEntry(gRunAtStartup ? exe : NULL);
    if (taskExists()) {
      int code = configureViaUac();  // removes the task
      if (code != 0 && taskExists()) return;  // (it couldn't be removed without admin rights: it stays)
    }
    setTaskMarker(NULL, false);
    if (isElevated()) switchInstance(false, exe);
  }
}

static void toggleSetting(bool *value) {  // runAtStartup
  *value = !*value;
  settingsSetBool("runAtStartup", *value);
  applyStartup();
}

// ---------------------------------------------------------------- app icons
//
// "plexAppIcon": the Plex icon built into win-helper.exe (resource IDI_PLEX) replaces
// Plex's: in its windows (title bar, taskbar button, Alt+Tab) on the main thread, using
// the same window notifications as the title bar colors; in its shortcuts (Start menu,
// taskbar pins, desktop) on a thread of its own, which points them at the icon in this
// exe and keeps their original icons in shortcut-icons.txt to put back.

#define IDI_PLEX 201
#define MAX_ICONS 4
typedef struct {
  wchar_t app[64];  // Plex.exe
  HICON big, small;
} AppIcon;
static AppIcon gIcons[MAX_ICONS];
static int gIconCount;
static volatile bool gPlexIcon = true;  // settings.yaml: plexAppIcon
static HANDLE gShortcutWake;            // tells the shortcut thread to look again
static HWINEVENTHOOK gFgHook;

// The program file name of a window's process.
static bool windowExe(HWND w, wchar_t *name) {
  DWORD pid = 0;
  GetWindowThreadProcessId(w, &pid);
  HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!p) return false;
  wchar_t path[MAX_PATH];
  DWORD n = MAX_PATH;
  bool ok = QueryFullProcessImageNameW(p, 0, path, &n);
  CloseHandle(p);
  if (!ok) return false;
  const wchar_t *base = wcsrchr(path, L'\\');
  _snwprintf(name, 64, L"%ls", base ? base + 1 : path);
  return true;
}

// Windows that have a taskbar button (and so an icon worth replacing).
static bool appWindow(HWND w) {
  if (GetAncestor(w, GA_ROOT) != w) return false;
  LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
  if (ex & WS_EX_TOOLWINDOW) return false;
  return !GetWindow(w, GW_OWNER) || (ex & WS_EX_APPWINDOW);
}

static const AppIcon *iconFor(const wchar_t *exe) {
  for (int i = 0; i < gIconCount; i++)
    if (!_wcsicmp(exe, gIcons[i].app)) return &gIcons[i];
  return NULL;
}

static void setWindowIcons(HWND w, HICON big, HICON small) {
  SendMessageTimeoutW(w, WM_SETICON, ICON_BIG, (LPARAM)big, SMTO_ABORTIFHUNG, 200, NULL);
  SendMessageTimeoutW(w, WM_SETICON, ICON_SMALL, (LPARAM)small, SMTO_ABORTIFHUNG, 200, NULL);
}

// Gives a window its replacement icon, if its app has one. onlyIfChanged: only when the
// app has put its own icon back.
static void iconApply(HWND w, const wchar_t *exe, bool onlyIfChanged) {
  const AppIcon *icon = iconFor(exe);
  if (!icon || !appWindow(w)) return;
  if (onlyIfChanged) {
    DWORD_PTR current = 0;
    SendMessageTimeoutW(w, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 200, &current);
    if ((HICON)current == icon->big) return;
  }
  setWindowIcons(w, icon->big, icon->small);
  LOG("app icon: applied to a %ls window\n", exe);
}

static void CALLBACK fgEvent(HWINEVENTHOOK h, DWORD ev, HWND w, LONG obj, LONG child, DWORD thread, DWORD time) {
  (void)h; (void)ev; (void)obj; (void)child; (void)thread; (void)time;
  videoEvaluate();
  gamepadBacklightEvaluate();
  wchar_t exe[64];
  if (w && gIconCount && windowExe(w, exe)) iconApply(w, exe, true);
}

typedef struct { AppIcon *old; int oldCount; } IconEnum;

static BOOL CALLBACK iconEnum(HWND w, LPARAM lp) {
  IconEnum *e = (IconEnum *)lp;
  wchar_t exe[64];
  if (!IsWindowVisible(w) || !appWindow(w) || !windowExe(w, exe)) return TRUE;
  if (iconFor(exe)) { iconApply(w, exe, false); return TRUE; }
  for (int i = 0; i < e->oldCount; i++)  // its icon was removed: back to the app's own
    if (!_wcsicmp(exe, e->old[i].app)) { setWindowIcons(w, NULL, NULL); break; }
  return TRUE;
}

static void windowWatchUpdate(void);

// (Re)loads the built-in icons that are turned on and updates open windows. Main thread.
static void iconsLoad(void) {
  static AppIcon old[MAX_ICONS];
  int oldCount = gIconCount;
  memcpy(old, gIcons, sizeof gIcons);
  gIconCount = 0;
  UINT dpi = GetDpiForSystem();
  int big = MulDiv(32, dpi, 96), small = MulDiv(16, dpi, 96);
  if (gPlexIcon) {
    AppIcon icon;
    wcscpy(icon.app, L"Plex.exe");
    icon.big = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_PLEX), IMAGE_ICON, big, big, 0);
    icon.small = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_PLEX), IMAGE_ICON, small, small, 0);
    if (icon.big && icon.small) gIcons[gIconCount++] = icon;
    else {
      if (icon.big) DestroyIcon(icon.big);
      if (icon.small) DestroyIcon(icon.small);
    }
  }
  LOG("app icons: %d\n", gIconCount);
  windowWatchUpdate();
  IconEnum e = { old, oldCount };
  EnumWindows(iconEnum, (LPARAM)&e);
  for (int i = 0; i < oldCount; i++) {  // the windows have the new ones by now
    DestroyIcon(old[i].big);
    DestroyIcon(old[i].small);
  }
  if (gShortcutWake) SetEvent(gShortcutWake);
}

// ---- shortcuts (their own thread)

typedef struct { wchar_t lnk[MAX_PATH], icon[MAX_PATH]; int index; } ShortcutRecord;
static ShortcutRecord gRecords[256];
static int gRecordCount;
static bool gRecordsDirty;

static void recordsLoad(void) {
  gRecordCount = 0;
  wchar_t path[MAX_PATH];
  if (!dataFile(path, L"shortcut-icons.txt")) return;
  FILE *f = _wfopen(path, L"rb");  // UTF-16, as written below
  if (!f) return;
  wchar_t line[MAX_PATH * 2 + 32];
  while (gRecordCount < 256 && fgetws(line, MAX_PATH * 2 + 32, f)) {
    wchar_t *tab1 = wcschr(line, L'\t'), *tab2 = tab1 ? wcschr(tab1 + 1, L'\t') : NULL;
    if (!tab2) continue;
    *tab1 = *tab2 = 0;
    ShortcutRecord *r = &gRecords[gRecordCount++];
    _snwprintf(r->lnk, MAX_PATH, L"%ls", line);
    _snwprintf(r->icon, MAX_PATH, L"%ls", tab1 + 1);
    r->index = _wtoi(tab2 + 1);
  }
  fclose(f);
}

static void recordsSave(void) {
  wchar_t path[MAX_PATH];
  if (!gRecordsDirty || !dataFile(path, L"shortcut-icons.txt")) return;
  gRecordsDirty = false;
  if (!gRecordCount) { DeleteFileW(path); return; }
  FILE *f = _wfopen(path, L"wb");
  if (!f) return;
  for (int i = 0; i < gRecordCount; i++) fwprintf(f, L"%ls\t%ls\t%d\n", gRecords[i].lnk, gRecords[i].icon, gRecords[i].index);
  fclose(f);
}

static ShortcutRecord *recordFor(const wchar_t *lnk) {
  for (int i = 0; i < gRecordCount; i++)
    if (!_wcsicmp(gRecords[i].lnk, lnk)) return &gRecords[i];
  return NULL;
}

static void recordDrop(ShortcutRecord *r) {
  *r = gRecords[--gRecordCount];
  gRecordsDirty = true;
}

// The app a shortcut starts: its target's file name, or for apps started through
// Squirrel's Update.exe (Discord, Teams, ...) the app after "--processStart".
static bool shortcutApp(IShellLinkW *link, wchar_t *app) {
  wchar_t target[MAX_PATH], args[1024];
  if (IShellLinkW_GetPath(link, target, MAX_PATH, NULL, 0) != S_OK || !target[0]) return false;
  const wchar_t *base = wcsrchr(target, L'\\');
  base = base ? base + 1 : target;
  if (!_wcsicmp(base, L"Update.exe") && SUCCEEDED(IShellLinkW_GetArguments(link, args, 1024))) {
    wchar_t *p = wcsstr(args, L"--processStart");
    if (p) {
      p += 14;
      while (*p == L' ') p++;
      bool quoted = *p == L'"';
      if (quoted) p++;
      wchar_t *end = p;
      while (*end && (quoted ? *end != L'"' : *end != L' ')) end++;
      _snwprintf(app, 64, L"%.*ls", (int)(end - p), p);
      return *app != 0;
    }
  }
  _snwprintf(app, 64, L"%ls", base);
  return true;
}

typedef struct { wchar_t app[64]; int resource; } IconFile;

// Is this icon file there? (Environment variables like %USERPROFILE% expanded.)
static bool iconFileExists(const wchar_t *path) {
  wchar_t full[MAX_PATH];
  if (!path[0] || !ExpandEnvironmentStringsW(path, full, MAX_PATH)) return false;
  return GetFileAttributesW(full) != INVALID_FILE_ATTRIBUTES;
}

// Brings one shortcut in line with the built-in icons (in exe). Returns true if it changed.
static bool shortcutUpdate(const wchar_t *lnk, const IconFile *icons, int iconCount, const wchar_t *exe) {
  IShellLinkW *link;
  IPersistFile *file;
  bool changed = false;
  if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link))) return false;
  if (SUCCEEDED(IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&file))) {
    wchar_t app[64], current[MAX_PATH] = L"";
    int index = 0, wanted = 0;  // wanted: the icon's resource ID
    if (SUCCEEDED(IPersistFile_Load(file, lnk, STGM_READ)) && shortcutApp(link, app)) {
      IShellLinkW_GetIconLocation(link, current, MAX_PATH, &index);
      for (int i = 0; i < iconCount && !wanted; i++)
        if (!_wcsicmp(app, icons[i].app)) wanted = icons[i].resource;
      ShortcutRecord *r = recordFor(lnk);
      if (wanted && (_wcsicmp(current, exe) || index != -wanted)) {
        // Is the current icon one of ours: this exe's, or from the icon folders of
        // Win-Helper up to 1.49 (an icon named after the app, or its icon-cache)? Then it
        // isn't the original; otherwise it is, possibly rewritten by an app update since.
        const wchar_t *curFile = wcsrchr(current, L'\\');
        curFile = curFile ? curFile + 1 : current;
        const wchar_t *exeFile = wcsrchr(exe, L'\\');
        exeFile = exeFile ? exeFile + 1 : exe;
        size_t appLen = wcslen(app) - 4;  // without .exe
        bool ours = !_wcsicmp(curFile, exeFile) || wcsstr(current, L"\\Win-Helper\\icon-cache\\") ||
                    (!_wcsnicmp(curFile, app, appLen) && curFile[appLen] == L'.');
        if (!r && gRecordCount < 256) {
          r = &gRecords[gRecordCount++];
          _snwprintf(r->lnk, MAX_PATH, L"%ls", lnk);
          r->icon[0] = 0;  // if the current one is ours, the original is the app's own icon
          r->index = 0;
          gRecordsDirty = true;
        }
        if (r) {
          if (!ours) {
            _snwprintf(r->icon, MAX_PATH, L"%ls", current);
            r->index = index;
            gRecordsDirty = true;
          }
          IShellLinkW_SetIconLocation(link, exe, -wanted);
          changed = SUCCEEDED(IPersistFile_Save(file, lnk, TRUE));
        }
      } else if (!wanted && r) {  // its icon was turned off: put the original back
        // (or the app's own icon, if the original icon file is gone)
        if (iconFileExists(r->icon)) IShellLinkW_SetIconLocation(link, r->icon, r->index);
        else IShellLinkW_SetIconLocation(link, L"", 0);
        changed = SUCCEEDED(IPersistFile_Save(file, lnk, TRUE));
        recordDrop(r);
      }
    }
    IPersistFile_Release(file);
  }
  IShellLinkW_Release(link);
  if (changed) {
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, lnk, NULL);
    LOG("app icon: updated shortcut %ls\n", lnk);
  }
  return changed;
}

static int shortcutsInFolder(const wchar_t *dir, int depth, const IconFile *icons, int iconCount, const wchar_t *exe) {
  wchar_t pattern[MAX_PATH], path[MAX_PATH];
  _snwprintf(pattern, MAX_PATH, L"%ls\\*", dir);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pattern, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  int changed = 0;
  do {
    if (fd.cFileName[0] == L'.') continue;
    _snwprintf(path, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (depth < 4) changed += shortcutsInFolder(path, depth + 1, icons, iconCount, exe);
    } else {
      const wchar_t *dot = wcsrchr(fd.cFileName, L'.');
      if (dot && !_wcsicmp(dot, L".lnk")) changed += shortcutUpdate(path, icons, iconCount, exe);
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return changed;
}

#define SHORTCUT_FOLDERS 5
static void shortcutFolders(wchar_t dirs[SHORTCUT_FOLDERS][MAX_PATH]) {
  static const int ids[SHORTCUT_FOLDERS - 1] = { CSIDL_PROGRAMS, CSIDL_COMMON_PROGRAMS, CSIDL_DESKTOPDIRECTORY,
                                                 CSIDL_COMMON_DESKTOPDIRECTORY };
  for (int i = 0; i < SHORTCUT_FOLDERS - 1; i++)
    if (FAILED(SHGetFolderPathW(NULL, ids[i], NULL, 0, dirs[i]))) dirs[i][0] = 0;
  const wchar_t *appData = _wgetenv(L"APPDATA");  // taskbar pins
  _snwprintf(dirs[SHORTCUT_FOLDERS - 1], MAX_PATH, L"%ls\\Microsoft\\Internet Explorer\\Quick Launch\\User Pinned",
             appData ? appData : L"");
}

// Every shortcut against the built-in icons; with restoreAll, every recorded shortcut back
// to its original icon (for uninstalling).
static void shortcutsUpdate(bool restoreAll) {
  IconFile icons[MAX_ICONS];
  int iconCount = 0;
  wchar_t exe[MAX_PATH];
  if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return;
  if (!restoreAll && gPlexIcon) {
    wcscpy(icons[iconCount].app, L"Plex.exe");
    icons[iconCount++].resource = IDI_PLEX;
  }
  recordsLoad();
  wchar_t dirs[SHORTCUT_FOLDERS][MAX_PATH];
  shortcutFolders(dirs);
  int changed = 0;
  for (int i = 0; i < SHORTCUT_FOLDERS; i++)
    if (dirs[i][0]) changed += shortcutsInFolder(dirs[i], 0, icons, iconCount, exe);
  for (int i = gRecordCount - 1; i >= 0; i--)  // recorded shortcuts that are gone
    if (GetFileAttributesW(gRecords[i].lnk) == INVALID_FILE_ATTRIBUTES) recordDrop(&gRecords[i]);
  recordsSave();
  if (changed) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);  // refresh icons everywhere
}

static DWORD WINAPI shortcutThread(void *arg) {
  (void)arg;
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  wchar_t dirs[SHORTCUT_FOLDERS][MAX_PATH];
  shortcutFolders(dirs);
  HANDLE handles[SHORTCUT_FOLDERS + 1];
  DWORD count = 0;
  handles[count++] = gShortcutWake;
  for (int i = 0; i < SHORTCUT_FOLDERS; i++) {
    HANDLE h = dirs[i][0] ? FindFirstChangeNotificationW(dirs[i], TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE)
                          : INVALID_HANDLE_VALUE;
    if (h != INVALID_HANDLE_VALUE) handles[count++] = h;
  }
  for (;;) {
    DWORD r = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
    if (r >= WAIT_OBJECT_0 + count) break;
    if (r > WAIT_OBJECT_0) {  // shortcuts were added or changed (an app installed or updated)
      FindNextChangeNotification(handles[r - WAIT_OBJECT_0]);
      Sleep(2000);  // let the installer finish
      for (DWORD i = 1; i < count; i++)  // and take the notifications that came meanwhile
        if (WaitForSingleObject(handles[i], 0) == WAIT_OBJECT_0) FindNextChangeNotification(handles[i]);
    }
    shortcutsUpdate(false);
  }
  return 0;
}

// ---- settings and startup

// After loading settings (plexAppIcon changed), and at startup. Main thread of the running
// copy only.
static void iconsUpdate(void) {
  if (!gWnd) return;
  if (!gShortcutWake) {
    gShortcutWake = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, shortcutThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
  }
  iconsLoad();  // also wakes the shortcut thread
}

// ---------------------------------------------------------------- Steam and G-Helper// ---------------------------------------------------------------- Steam and G-Helper
//
// While G-Helper (the ASUS laptop app) is running, Steam changes its modes, by sending
// G-Helper's own hotkeys (see its InputDispatcher.cs):
// - "gHelperEnableGpuWhileSteamOpen": a Steam window opening turns the GPU on (Standard) if it was in Eco, so it's ready
//   before a game starts, on the power brick; with Steam's windows closed (or on battery or USB-C)
//   and no game running it goes back to Eco after 5 seconds, if it's still on;
// - "gHelperChangeModesForSteamGames": a running Steam game gets turbo, or its mode in "gHelperSteamGameModes", and the mode from
//   before comes back when it ends. A mode switched to during a game is remembered for
//   it in gHelperSteamGameModes (written into settings.yaml).
// The current modes come from G-Helper's config.json, which it writes about 2 seconds
// after a change. Steam's windows come from the window notifications (title bar colors),
// the running game from Steam's RunningAppID registry value. Nothing is polled.

#define MAX_GAME_MODES 64
static bool gSteamModes = true;                 // settings.yaml: gHelperChangeModesForSteamGames (performance modes)
static bool gSteamGpu = true;                   // settings.yaml: gHelperEnableGpuWhileSteamOpen
static bool gSteamLearn = true;                 // settings.yaml: gHelperRememberModesOfSteamGames
static char gGameNames[MAX_GAME_MODES][128];    // settings.yaml: gHelperSteamGameModes (name or app ID)
static int gGameModes[MAX_GAME_MODES];          // G-Helper mode for each
static int gGameModeCount;
static char gSteamGameKey[128];                 // the running game's name (or app ID)
static bool gSteamOpen;                         // a Steam window is open
static DWORD gSteamGame;                        // the running game's app ID, 0 for none
static bool gGpuOnByUs;                         // the GPU was turned on here (from Eco)
static int gPerfSaved = -1, gPerfSet = -1;      // the mode from before a game, and the one set for it
static HKEY gSteamKey;
static HANDLE gSteamKeyEvent;
static bool gSteamRecheckPending, gHotkeysOffNoted;

#define GH_BALANCED 0  // G-Helper's performance modes
#define GH_TURBO 1
static const char *const kModeNames[5] = { "balanced", "turbo", "silent", "custom1", "custom2" };

static int modeFromName(const char *name) {
  for (int i = 0; i < 5; i++)
    if (!_stricmp(name, kModeNames[i])) return i;
  return -1;
}

static void settingsSetGameMode(const char *game, int mode);
#define GH_GPU_ECO 0   // and GPU modes
#define GH_GPU_STANDARD 1

typedef struct {
  char text[32768];
} GHelperConfig;

// G-Helper's process while it runs (signaled when it exits), found at startup and when one
// of its windows is created.
static HANDLE gGHelperProcess;

static bool gHelperRunning(void) { return gGHelperProcess != NULL; }

// Looks for a running G-Helper. Returns true if one is (newly or already) known.
static bool gHelperFind(void) {
  if (gGHelperProcess) return true;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W pe = { .dwSize = sizeof pe };
  for (BOOL ok = Process32FirstW(snap, &pe); ok && !gGHelperProcess; ok = Process32NextW(snap, &pe))
    if (!_wcsicmp(pe.szExeFile, L"GHelper.exe")) gGHelperProcess = OpenProcess(SYNCHRONIZE, FALSE, pe.th32ProcessID);
  CloseHandle(snap);
  if (gGHelperProcess) LOG("G-Helper: running\n");
  return gGHelperProcess != NULL;
}

static bool gHelperConfigRead(GHelperConfig *c) {
  wchar_t path[MAX_PATH];
  const wchar_t *appData = _wgetenv(L"APPDATA");
  if (!appData) return false;
  _snwprintf(path, MAX_PATH, L"%ls\\GHelper\\config.json", appData);
  FILE *f = _wfopen(path, L"rb");
  if (!f) return false;
  size_t n = fread(c->text, 1, sizeof c->text - 1, f);
  fclose(f);
  c->text[n] = 0;
  return n > 0;
}

// A value in G-Helper's config: "name": 1 or "name": "text" (copied to str if given).
static bool gHelperValue(const GHelperConfig *c, const char *name, int *num, char *str, size_t strLen) {
  char key[64];
  snprintf(key, sizeof key, "\"%s\"", name);
  const char *p = strstr(c->text, key);
  if (!p) return false;
  p += strlen(key);
  while (*p == ' ' || *p == '\t') p++;
  if (*p++ != ':') return false;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
  if (*p == '"') {
    if (!str) return false;
    const char *end = strchr(++p, '"');
    if (!end) return false;
    snprintf(str, strLen, "%.*s", (int)(end - p), p);
    return true;
  }
  if (!num) return false;
  char *end;
  long v = strtol(p, &end, 10);
  if (end == p) return false;
  *num = (int)v;
  return true;
}

static int gHelperInt(const GHelperConfig *c, const char *name, int fallback) {
  int v;
  char s[16];
  if (gHelperValue(c, name, &v, NULL, 0)) return v;
  if (gHelperValue(c, name, NULL, s, sizeof s)) return atoi(s);  // some values are saved as text
  return fallback;
}

// Sends G-Helper's "modifier_keybind_alt" (Ctrl+Shift+Alt by default) with key. On the
// remap thread, which keeps track of the modifiers being held.
static void gHelperHotkey(const GHelperConfig *c, UINT vk) {
  char mods[64] = "shift-control-alt";
  gHelperValue(c, "modifier_keybind_alt", NULL, mods, sizeof mods);
  if (!mods[0]) strcpy(mods, "shift-control-alt");
  for (char *m = mods; *m; m++) *m = (char)tolower((unsigned char)*m);
  BYTE km = (strstr(mods, "control") ? KM_CTRL : 0) | (strstr(mods, "alt") ? KM_ALT : 0) |
            (strstr(mods, "shift") ? KM_SHIFT : 0) | (strstr(mods, "win") ? KM_WIN : 0);
  if (gHookWnd) PostMessageW(gHookWnd, WM_SEND_COMBO, vk, km);
}

// The hotkey for performance mode 0-4: G-Helper's "keybind_profile_N", or its default.
static void gHelperSetMode(const GHelperConfig *c, int mode) {
  static const UINT defaults[5] = { VK_F17, VK_F18, VK_F16, VK_F19, VK_F20 };
  char name[32];
  snprintf(name, sizeof name, "keybind_profile_%d", mode);
  gHelperHotkey(c, (UINT)gHelperInt(c, name, (int)defaults[mode]));
  LOG("G-Helper: performance mode %d\n", mode);
}

static void gHelperSetGpu(const GHelperConfig *c, int gpu) {
  gHelperHotkey(c, gpu == GH_GPU_ECO ? VK_F14 : VK_F15);
  LOG("G-Helper: GPU %s\n", gpu == GH_GPU_ECO ? "Eco" : "Standard");
}

// G-Helper running, with its hotkeys on, and its config read: ready to switch.
static bool gHelperWanted(void) { return gSteamModes || gSteamGpu; }  // anything to switch for Steam?

static bool gHelperReady(GHelperConfig *c) {
  if (!gHelperRunning()) {  // not noticed starting? Look once more before giving up
    if (!gHelperFind()) { LOG("G-Helper: not running, nothing switched\n"); return false; }
    PostMessageW(gWnd, WM_WATCH_UPDATE, 0, 0);
  }
  if (!gHelperConfigRead(c)) { LOG("G-Helper: couldn't read its config.json\n"); return false; }
  if (gHelperInt(c, "skip_hotkeys", 0) == 1) {
    LOG("G-Helper: its hotkeys are turned off\n");
    if (!gHotkeysOffNoted) {
      gHotkeysOffNoted = true;
      trayNotify(L"G-Helper hotkeys are off",
                 L"Win-Helper switches G-Helper's modes for Steam with G-Helper's hotkeys, which are turned off in G-Helper.");
    }
    return false;
  }
  return true;
}

static bool steamWindow(HWND w) {
  wchar_t exe[64];
  if (!IsWindowVisible(w) || !appWindow(w) || !windowExe(w, exe)) return false;
  if (_wcsicmp(exe, L"steam.exe") && _wcsicmp(exe, L"steamwebhelper.exe")) return false;
  BOOL cloaked = FALSE;
  DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
  RECT r;
  return !cloaked && GetWindowRect(w, &r) && r.right - r.left > 100 && r.bottom - r.top > 100;
}

static BOOL CALLBACK steamEnum(HWND w, LPARAM lp) {
  if (steamWindow(w)) { *(bool *)lp = true; return FALSE; }
  return TRUE;
}

static bool pluggedIn(void) {
  SYSTEM_POWER_STATUS ps;
  return !GetSystemPowerStatus(&ps) || ps.ACLineStatus != 0;  // 1 plugged in, 255 unknown: as plugged in
}

// Charging through USB-C rather than the barrel connector (the power brick)? ASUS reports
// the charger type through its ACPI driver (G-Helper: Program.ReadPowerSource): bit 0 the
// barrel connector, bit 1 USB-C. Not ASUS, or unknown: false.
static bool onUsbC(void) {
  HANDLE h = CreateFileW(L"\\\\.\\ATKACPI", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                         OPEN_EXISTING, 0, NULL);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD in[4] = { 0x53545344 /* DSTS */, 8, 0x0012006C /* charger mode */, 0 }, out[4] = { 0 }, got = 0;
  BOOL ok = DeviceIoControl(h, 0x0022240C, in, sizeof in, out, sizeof out, &got, NULL);
  CloseHandle(h);
  int mode = ok ? (int)out[0] - 65536 : 0;
  return mode > 0 && !(mode & 1);
}

// Power the GPU may be turned on with: the power brick, not USB-C or the battery.
static bool brickPower(void) {
  return pluggedIn() && !onUsbC();
}

// The GPU is wanted while a Steam window is open and the laptop runs on its power brick
// (not USB-C, which usually can't keep up, or the battery). Turned on
// here (from Eco) when it is; back to Eco 5 seconds after it isn't, once no game is
// running (switching the GPU off under a game can crash it).
static void steamGpuUpdate(void) {
  bool plugged = pluggedIn(), brick = plugged && !onUsbC(), want = gSteamOpen && brick && gSteamGpu;
  if (gSteamOpen && !brick && !gGpuOnByUs && gSteamGpu)
    LOG("G-Helper: %s, GPU left in Eco\n", plugged ? "on USB-C power" : "on battery");
  if (want && !gGpuOnByUs) {
    GHelperConfig *c = malloc(sizeof *c);
    if (c && gHelperReady(c)) {
      int gpu = gHelperInt(c, "gpu_mode", -1), autoGpu = gHelperInt(c, "gpu_auto", 0);
      if (gpu == GH_GPU_ECO && autoGpu != 1) {
        gHelperSetGpu(c, GH_GPU_STANDARD);
        gGpuOnByUs = true;
      } else {
        LOG("G-Helper: GPU %s, left as it is\n", autoGpu == 1 ? "in Optimized mode" : gpu == GH_GPU_STANDARD ? "already on" : "not in Eco");
      }
    }
    free(c);
  }
  if (gGpuOnByUs && !want && !gSteamGame) SetTimer(gWnd, TIMER_STEAM_ECO, 5000, NULL);
  else KillTimer(gWnd, TIMER_STEAM_ECO);
}

static void steamEcoCheck(void) { steamGpuUpdate(); }

static void steamEcoTimer(void) {
  KillTimer(gWnd, TIMER_STEAM_ECO);
  if (!gGpuOnByUs || (gSteamOpen && brickPower()) || gSteamGame) return;
  gGpuOnByUs = false;
  GHelperConfig *c = malloc(sizeof *c);
  if (c && gHelperReady(c) && gHelperInt(c, "gpu_mode", -1) == GH_GPU_STANDARD && gHelperInt(c, "gpu_auto", 0) != 1)
    gHelperSetGpu(c, GH_GPU_ECO);
  else LOG("G-Helper: GPU changed meanwhile, left as it is\n");
  free(c);
}

// Plugged in or unplugged (WM_POWERBROADCAST).
static void steamPowerChanged(void) {
  if (!gSteamGpu || !gWnd) return;
  LOG("power: %s\n", !pluggedIn() ? "on battery" : onUsbC() ? "USB-C" : "power brick");
  steamGpuUpdate();
}

static void steamOpenChanged(bool open) {
  if (open == gSteamOpen) return;
  gSteamOpen = open;
  LOG("Steam window %s\n", open ? "open" : "closed");
  steamGpuUpdate();
}

// Steam's windows, again: after windows were hidden or closed.
static void steamRecheck(void) {
  gSteamRecheckPending = false;
  bool open = false;
  EnumWindows(steamEnum, (LPARAM)&open);
  steamOpenChanged(open);
}

// From the window notifications.
static void steamWindowEvent(DWORD ev, HWND w) {
  if (!gSteamGpu) return;
  if (ev == EVENT_OBJECT_SHOW) { if (!gSteamOpen && steamWindow(w)) steamOpenChanged(true); return; }
  if (gSteamOpen && !gSteamRecheckPending) {  // hidden or closed: is a Steam window still open?
    gSteamRecheckPending = true;
    SetTimer(gWnd, TIMER_STEAM_WINDOWS, 500, NULL);
  }
}

// A game's name in Steam, from the appmanifest file in one of its library folders.
static wchar_t gSteamGameDir[MAX_PATH];  // the running game's install folder
static bool gGamepad;  // a gamepad is connected (defined with the gamepad backlight code)

// A game's name in Steam and its install folder (dir, if given), from the appmanifest file
// in one of Steam's library folders.
static bool steamGameName(DWORD id, char *name, size_t len, wchar_t *dir) {
  wchar_t steam[MAX_PATH], path[MAX_PATH];
  DWORD size = sizeof steam;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, NULL, steam, &size) != ERROR_SUCCESS)
    return false;
  static char text[65536];
  _snwprintf(path, MAX_PATH, L"%ls\\steamapps\\libraryfolders.vdf", steam);
  FILE *f = _wfopen(path, L"rb");
  size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
  if (f) fclose(f);
  text[n] = 0;
  // Libraries: Steam's own folder, then every "path" in libraryfolders.vdf.
  char libs[16][MAX_PATH];
  int count = 0;
  snprintf(libs[count++], MAX_PATH, "%ls", steam);
  for (const char *p = text; count < 16 && (p = strstr(p, "\"path\"")); ) {
    p += 6;
    const char *q = strchr(p, '"');
    const char *e = q ? strchr(q + 1, '"') : NULL;
    if (!e) break;
    char *out = libs[count++];
    size_t o = 0;
    for (const char *s = q + 1; s < e && o < MAX_PATH - 1; s++) {
      if (s[0] == '\\' && s[1] == '\\') s++;  // VDF escapes backslashes
      out[o++] = *s;
    }
    out[o] = 0;
    p = e + 1;
  }
  for (int i = 0; i < count; i++) {
    wchar_t lib[MAX_PATH];
    if (!MultiByteToWideChar(CP_UTF8, 0, libs[i], -1, lib, MAX_PATH)) continue;
    _snwprintf(path, MAX_PATH, L"%ls\\steamapps\\appmanifest_%lu.acf", lib, id);
    f = _wfopen(path, L"rb");
    if (!f) continue;
    n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = 0;
    const char *p = strstr(text, "\"name\"");
    const char *q = p ? strchr(p + 6, '"') : NULL;
    const char *e = q ? strchr(q + 1, '"') : NULL;
    if (!e) continue;
    snprintf(name, len, "%.*s", (int)(e - q - 1), q + 1);
    if (dir) {  // steamapps\common\<installdir>
      dir[0] = 0;
      const char *ip = strstr(text, "\"installdir\"");
      const char *iq = ip ? strchr(ip + 12, '"') : NULL;
      const char *ie = iq ? strchr(iq + 1, '"') : NULL;
      wchar_t install[MAX_PATH];
      char raw[MAX_PATH];
      if (ie) {
        snprintf(raw, sizeof raw, "%.*s", (int)(ie - iq - 1), iq + 1);
        if (MultiByteToWideChar(CP_UTF8, 0, raw, -1, install, MAX_PATH))
          _snwprintf(dir, MAX_PATH, L"%ls\\steamapps\\common\\%ls", lib, install);
        for (wchar_t *c = dir; *c; c++)  // Steam's own path (SteamPath) uses forward slashes
          if (*c == L'/') *c = L'\\';
      }
    }
    return true;
  }
  return false;
}

// The game's entry in gHelperSteamGameModes (by name or app ID), or -1.
static int steamGameEntry(DWORD id, const char *name) {
  char idText[16];
  snprintf(idText, sizeof idText, "%lu", id);
  for (int i = 0; i < gGameModeCount; i++)
    if (!strcmp(gGameNames[i], idText) || (name[0] && !_stricmp(gGameNames[i], name))) return i;
  return -1;
}

static void gamepadBacklightEvaluate(void);

// The running game's performance mode (when it starts, or when G-Helper starts during it).
static void steamGameSetMode(void) {
  if (!gSteamGame || !gSteamModes) return;
  GHelperConfig *c = malloc(sizeof *c);
  if (c && gHelperReady(c)) {
    int e = steamGameEntry(gSteamGame, gSteamGameKey);
    int target = e >= 0 ? gGameModes[e] : GH_TURBO;
    int now = gHelperInt(c, "performance_mode", -1);
    if (gPerfSaved < 0) gPerfSaved = now;  // not again for a next game
    if (gPerfSaved >= 0 && now != target) gHelperSetMode(c, target);
    gPerfSet = target;
  }
  free(c);
}

static void steamGameChanged(DWORD id) {
  if (id == gSteamGame) return;
  DWORD before = gSteamGame;
  if (before) {  // ended (or another game started right after)
    LOG("Steam game ended (app ID %lu)\n", before);
    GHelperConfig *c = malloc(sizeof *c);
    if (gPerfSaved >= 0 && c && gHelperReady(c)) {
      int now = gHelperInt(c, "performance_mode", -1);
      if (gSteamLearn && now >= 0 && now <= 4 && now != gPerfSet) {  // switched during the game: remember it for the game
        int e = steamGameEntry(before, gSteamGameKey);
        if (e < 0 && gGameModeCount < MAX_GAME_MODES) {
          e = gGameModeCount++;
          snprintf(gGameNames[e], 128, "%s", gSteamGameKey);
        }
        if (e >= 0) {
          gGameModes[e] = now;
          settingsSetGameMode(gGameNames[e], now);
          LOG("G-Helper: %s remembered for \"%s\"\n", kModeNames[now], gGameNames[e]);
        }
      }
      if (!id && gPerfSaved <= 4 && now != gPerfSaved) gHelperSetMode(c, gPerfSaved);  // the mode from before
    }
    free(c);
    if (!id) gPerfSaved = gPerfSet = -1;
  }
  gSteamGame = id;
  if (id) {
    char name[128] = "";
    steamGameName(id, name, sizeof name, gSteamGameDir);
    LOG("Steam game folder: %ls; gamepad: %s\n", gSteamGameDir[0] ? gSteamGameDir : L"(not found)",
        gGamepad ? "connected" : "none");
    if (name[0]) snprintf(gSteamGameKey, sizeof gSteamGameKey, "%s", name);
    else snprintf(gSteamGameKey, sizeof gSteamGameKey, "%lu", id);
    LOG("Steam game started: \"%s\" (app ID %lu)\n", name, id);
    steamGameSetMode();
  }
  if (!id) gSteamGameDir[0] = 0;
  steamEcoCheck();
  gamepadBacklightEvaluate();
  cmfGameUpdate();
}

static DWORD steamRunningGame(void) {
  DWORD id = 0, size = sizeof id;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"RunningAppID", RRF_RT_REG_DWORD, NULL, &id, &size) != ERROR_SUCCESS)
    return 0;
  return id;
}

static void steamKeyWatch(void) {  // (again) after each change
  if (gSteamKey && gSteamKeyEvent)
    RegNotifyChangeKeyValue(gSteamKey, FALSE, REG_NOTIFY_CHANGE_LAST_SET, gSteamKeyEvent, TRUE);
}

// The registry said something changed in Steam's key.
static void steamKeyChanged(void) {
  steamKeyWatch();
  steamGameChanged(steamRunningGame());  // its G-Helper part only with gHelperChangeModesForSteamGames
}

static void gHelperCatchUp(void);

// After loading settings, and at startup. Main thread of the running copy only.
static void steamUpdate(void) {
  if (!gWnd) return;
  if (!gSteamKeyEvent) {
    gSteamKeyEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, NULL, 0, KEY_NOTIFY | KEY_QUERY_VALUE, NULL,
                        &gSteamKey, NULL) != ERROR_SUCCESS)
      gSteamKey = NULL;
    steamKeyWatch();
  }
  windowWatchUpdate();
  if (!gSteamGpu) {  // turned off: forget what was switched, so nothing is switched back
    KillTimer(gWnd, TIMER_STEAM_ECO);
    gGpuOnByUs = false;
    gSteamOpen = false;
  } else {
    steamRecheck();
  }
  if (!gSteamModes) gPerfSaved = gPerfSet = -1;
  steamGameChanged(steamRunningGame());  // the running game is followed for the gamepad backlight too
  if (gHelperWanted() && gHelperFind()) {  // already running
    windowWatchUpdate();
    gHelperCatchUp();
  }
}

// G-Helper started (a window of it was created; found here) or was already running when
// this was turned on: catch up after a moment, once its hotkeys are registered.
static void gHelperStarted(void) {
  if (!gHelperWanted() || !gHelperFind()) return;
  PostMessageW(gWnd, WM_WATCH_UPDATE, 0, 0);  // no need to watch for it starting any more (called from a notification)
  SetTimer(gWnd, TIMER_GHELPER_UP, 3000, NULL);
}

static void gHelperCatchUp(void) {
  KillTimer(gWnd, TIMER_GHELPER_UP);
  if (!gHelperRunning()) return;
  steamGpuUpdate();                     // Steam open and plugged in: GPU on
  if (gPerfSaved < 0) steamGameSetMode();  // a game running: its mode
}

// G-Helper's process ended (from the main loop).
static void gHelperExited(void) {
  CloseHandle(gGHelperProcess);
  gGHelperProcess = NULL;
  LOG("G-Helper: quit\n");
  // Nothing it was told to do can be undone without it: start over when it's back.
  KillTimer(gWnd, TIMER_STEAM_ECO);
  gGpuOnByUs = false;
  gPerfSaved = gPerfSet = -1;
  windowWatchUpdate();  // watch for it starting again
}


// ---------------------------------------------------------------- keyboard backlight and fullscreen video
//
// "keyboardBacklightOffOnFullscreenVideoPlayback": while the active window is
// fullscreen and its app reports "playing" to the Windows media controls, the ASUS
// keyboard backlight is off; afterwards it gets G-Helper's brightness back.
// - Fullscreen: Explorer tells an app bar (ABN_FULLSCREENAPP), plus the foreground
//   window notifications.
// - Playing: the Windows media sessions (Windows.Media.Control, used from C through its
//   vtables), checked once a second on a thread of its own, only while a window is
//   fullscreen.
// - Backlight: like G-Helper (AsusACPI.cs, Aura.cs): the ACPI call for TUF models and the
//   Aura HID feature report for ROG models, both sent; each model ignores the other.

static bool gVideoBacklight = true;      // settings.yaml: keyboardBacklightOffOnFullscreenVideoPlayback
static volatile HWND gVideoWindow;       // the fullscreen window being checked, or NULL
static HANDLE gVideoWake;
static bool gBacklightOff, gAppBar;
static bool gBacklightVideo, gBacklightGame;  // why it should be off: a fullscreen video, a gamepad game

static void backlightAcpi(int level) {
  HANDLE h = CreateFileW(L"\\\\.\\ATKACPI", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                         OPEN_EXISTING, 0, NULL);
  if (h == INVALID_HANDLE_VALUE) return;
  DWORD in[4] = { 0x53564544 /* DEVS */, 8, 0x00050021 /* TUF keyboard brightness */, 0x80u | (DWORD)(level & 0x7F) };
  BYTE out[16];
  DWORD got;
  DeviceIoControl(h, 0x0022240C, in, sizeof in, out, sizeof out, &got, NULL);
  CloseHandle(h);
}

static void backlightHid(int level) {
  static const USHORT pids[] = { 0x1a30, 0x1854, 0x1869, 0x1866, 0x19b6, 0x1822, 0x1837, 0x184a, 0x183d, 0x8502, 0x1807,
                                 0x17e0, 0x1abe, 0x1b4c, 0x1b6e, 0x1b2c, 0x8854, 0x1ce7, 0x1ce6, 0x1bf2, 0x1bf3, 0x1cd7,
                                 0x1cd8, 0x4b42, 0x18c6 };
  GUID hidGuid;
  HidD_GetHidGuid(&hidGuid);
  HDEVINFO set = SetupDiGetClassDevsW(&hidGuid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (set == INVALID_HANDLE_VALUE) return;
  SP_DEVICE_INTERFACE_DATA iface = { .cbSize = sizeof iface };
  for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &hidGuid, i, &iface); i++) {
    static BYTE detailBuf[1024];
    SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)detailBuf;
    detail->cbSize = sizeof *detail;
    if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, sizeof detailBuf, NULL, NULL)) continue;
    HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) continue;
    HIDD_ATTRIBUTES attr = { .Size = sizeof attr };
    bool asus = false;
    if (HidD_GetAttributes(h, &attr) && attr.VendorID == 0x0B05)
      for (size_t p = 0; p < sizeof pids / sizeof *pids; p++) asus |= attr.ProductID == pids[p];
    PHIDP_PREPARSED_DATA pre;
    if (asus && HidD_GetPreparsedData(h, &pre)) {
      HIDP_CAPS caps;
      if (HidP_GetCaps(pre, &caps) == HIDP_STATUS_SUCCESS && caps.FeatureReportByteLength >= 5) {
        BYTE report[256] = { 0x5A, 0xBA, 0xC5, 0xC4, (BYTE)level };
        if (caps.FeatureReportByteLength <= sizeof report) HidD_SetFeature(h, report, caps.FeatureReportByteLength);
      }
      HidD_FreePreparsedData(pre);
    }
    CloseHandle(h);
  }
  SetupDiDestroyDeviceInfoList(set);
}

static void backlightSet(int level) {
  backlightAcpi(level);
  backlightHid(level);
}

// The brightness G-Helper has saved (plugged in / on battery), or its default.
static int backlightNormal(void) {
  int level = 1;
  GHelperConfig *c = malloc(sizeof *c);
  if (c && gHelperConfigRead(c)) level = gHelperInt(c, pluggedIn() ? "keyboard_brightness" : "keyboard_brightness_ac", 1);
  free(c);
  return level < 0 ? 0 : level > 3 ? 3 : level;
}

// Off while a fullscreen video or a gamepad game wants it off, otherwise G-Helper's.
static void backlightUpdate(void) {
  bool off = gBacklightVideo || gBacklightGame;
  if (off == gBacklightOff) return;
  gBacklightOff = off;
  int level = off ? 0 : backlightNormal();
  backlightSet(level);
  LOG("keyboard backlight %s (%d)\n", off ? (gBacklightVideo ? "off: fullscreen video" : "off: gamepad game") : "back on", level);
}

static void backlightOff(bool off) {  // for fullscreen videos
  gBacklightVideo = off;
  backlightUpdate();
}

// ---- media sessions (thread)

typedef HRESULT (WINAPI *RoInitializeFn)(int);
typedef HRESULT (WINAPI *RoGetActivationFactoryFn)(HSTRING, REFIID, void **);
typedef HRESULT (WINAPI *WindowsCreateStringFn)(PCWSTR, UINT32, HSTRING *);
typedef HRESULT (WINAPI *WindowsDeleteStringFn)(HSTRING);
typedef PCWSTR (WINAPI *WindowsGetStringRawBufferFn)(HSTRING, UINT32 *);
static RoGetActivationFactoryFn pRoGetActivationFactory;
static WindowsCreateStringFn pWindowsCreateString;
static WindowsDeleteStringFn pWindowsDeleteString;
static WindowsGetStringRawBufferFn pWindowsGetStringRawBuffer;

// WinRT calls by vtable slot (IInspectable takes 0-5).
typedef HRESULT (STDMETHODCALLTYPE *GetPtrFn)(void *self, void **out);
typedef HRESULT (STDMETHODCALLTYPE *GetU32Fn)(void *self, UINT32 *out);
typedef HRESULT (STDMETHODCALLTYPE *GetAtFn)(void *self, UINT32 index, void **out);
typedef HRESULT (STDMETHODCALLTYPE *GetI32Fn)(void *self, INT32 *out);
#define VT(obj, slot) ((*(void ***)(obj))[slot])
#define RELEASE(obj) ((ULONG (STDMETHODCALLTYPE *)(void *))VT(obj, 2))(obj)

static const GUID IID_SessionManagerStatics = { 0x2050c4ee, 0x11a0, 0x57de, { 0xae, 0xd7, 0xc9, 0x7c, 0x70, 0x33, 0x82, 0x45 } };
static const GUID IID_AsyncInfo = { 0x00000036, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
static const PROPERTYKEY PKEY_AumId = { { 0x9f4c2855, 0x9f79, 0x4b39, { 0xa8, 0xd0, 0xe1, 0xd4, 0x2d, 0xe1, 0xd5, 0xf3 } }, 5 };

static void *mediaManager(void) {
  static void *manager;
  if (manager || !pRoGetActivationFactory) return manager;
  static const wchar_t cls[] = L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";
  HSTRING name;
  if (FAILED(pWindowsCreateString(cls, (UINT32)wcslen(cls), &name))) return NULL;
  void *statics = NULL, *op = NULL, *info = NULL;
  if (SUCCEEDED(pRoGetActivationFactory(name, &IID_SessionManagerStatics, &statics)) &&
      SUCCEEDED(((GetPtrFn)VT(statics, 6))(statics, &op)) &&  // RequestAsync
      SUCCEEDED(((HRESULT (STDMETHODCALLTYPE *)(void *, REFIID, void **))VT(op, 0))(op, &IID_AsyncInfo, &info))) {
    INT32 status = 0;  // 0 started, 1 completed
    for (int i = 0; i < 300 && SUCCEEDED(((GetI32Fn)VT(info, 7))(info, &status)) && status == 0; i++) Sleep(10);
    if (status == 1) ((GetPtrFn)VT(op, 8))(op, &manager);  // GetResults
  }
  if (info) RELEASE(info);
  if (op) RELEASE(op);
  if (statics) RELEASE(statics);
  pWindowsDeleteString(name);
  return manager;
}

// The names a window's app can have in the media sessions: its AppUserModelID (set on
// the window or the app's package) and its program file name.
typedef struct { wchar_t aumid[256], exe[64], base[64]; } VideoApp;

static void videoAppOf(HWND w, VideoApp *a) {
  memset(a, 0, sizeof *a);
  if (windowExe(w, a->exe)) {
    wcscpy(a->base, a->exe);
    wchar_t *dot = wcsrchr(a->base, L'.');
    if (dot) *dot = 0;
  }
  IPropertyStore *store;
  if (SUCCEEDED(SHGetPropertyStoreForWindow(w, &IID_IPropertyStore, (void **)&store))) {
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(IPropertyStore_GetValue(store, &PKEY_AumId, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
      _snwprintf(a->aumid, 256, L"%ls", v.pwszVal);
    PropVariantClear(&v);
    IPropertyStore_Release(store);
  }
  if (!a->aumid[0]) {  // packaged apps
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (p) {
      UINT32 len = 256;
      typedef LONG (WINAPI *GetAumidFn)(HANDLE, UINT32 *, PWSTR);
      GetAumidFn f = (GetAumidFn)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetApplicationUserModelId");
      if (f) f(p, &len, a->aumid);
      CloseHandle(p);
    }
  }
}

static bool videoAppMatches(const VideoApp *a, const wchar_t *session) {
  if (!session[0]) return false;
  if (a->aumid[0] && !_wcsicmp(session, a->aumid)) return true;
  if (a->exe[0] && !_wcsicmp(session, a->exe)) return true;
  if (wcslen(a->base) < 3) return false;
  wchar_t s[256], b[64];
  _snwprintf(s, 256, L"%ls", session);
  _snwprintf(b, 64, L"%ls", a->base);
  CharLowerW(s);
  CharLowerW(b);
  return wcsstr(s, b) != NULL;  // Chrome, MSEdge, VLC, Plex, ...
}

// Is a media session of this app playing? log: list the sessions in the debug log.
static bool videoPlaying(const VideoApp *a, bool log) {
  void *manager = mediaManager(), *sessions = NULL;
  if (!manager || FAILED(((GetPtrFn)VT(manager, 7))(manager, &sessions))) return false;  // GetSessions
  UINT32 count = 0;
  ((GetU32Fn)VT(sessions, 7))(sessions, &count);  // IVectorView::get_Size
  bool playing = false;
  for (UINT32 i = 0; i < count; i++) {
    void *session = NULL, *info = NULL;
    HSTRING id = NULL;
    if (FAILED(((GetAtFn)VT(sessions, 6))(sessions, i, &session)) || !session) continue;  // GetAt
    INT32 status = 0;  // 4 playing, 5 paused
    if (SUCCEEDED(((GetPtrFn)VT(session, 6))(session, (void **)&id)) &&  // SourceAppUserModelId
        SUCCEEDED(((GetPtrFn)VT(session, 9))(session, &info)) && info)    // GetPlaybackInfo
      ((GetI32Fn)VT(info, 7))(info, &status);                           // PlaybackStatus
    PCWSTR text = id ? pWindowsGetStringRawBuffer(id, NULL) : L"";
    bool match = videoAppMatches(a, text ? text : L"");
    if (log) LOG("  media session \"%ls\": %s%s\n", text ? text : L"", status == 4 ? "playing" : status == 5 ? "paused" : "other",
                 match ? " (this app)" : "");
    if (match && status == 4) playing = true;
    if (id) pWindowsDeleteString(id);
    if (info) RELEASE(info);
    RELEASE(session);
  }
  RELEASE(sessions);
  return playing;
}

static DWORD WINAPI videoThread(void *arg) {
  (void)arg;
  HMODULE combase = LoadLibraryW(L"combase.dll");
  RoInitializeFn roInit = combase ? (RoInitializeFn)(void *)GetProcAddress(combase, "RoInitialize") : NULL;
  if (combase) {
    pRoGetActivationFactory = (RoGetActivationFactoryFn)(void *)GetProcAddress(combase, "RoGetActivationFactory");
    pWindowsCreateString = (WindowsCreateStringFn)(void *)GetProcAddress(combase, "WindowsCreateString");
    pWindowsDeleteString = (WindowsDeleteStringFn)(void *)GetProcAddress(combase, "WindowsDeleteString");
    pWindowsGetStringRawBuffer = (WindowsGetStringRawBufferFn)(void *)GetProcAddress(combase, "WindowsGetStringRawBuffer");
  }
  if (!roInit || !pRoGetActivationFactory || !pWindowsCreateString || !pWindowsDeleteString || !pWindowsGetStringRawBuffer) {
    LOG("video: Windows media sessions not available\n");
    pRoGetActivationFactory = NULL;
  } else {
    roInit(1);  // RO_INIT_MULTITHREADED
  }
  HWND checked = NULL;
  VideoApp app;
  int last = -1;
  for (;;) {
    WaitForSingleObject(gVideoWake, gVideoWindow ? 1000 : INFINITE);
    HWND w = gVideoWindow;
    if (!w) { checked = NULL; last = -1; continue; }
    bool fresh = w != checked;
    if (fresh) {
      checked = w;
      last = -1;
      videoAppOf(w, &app);
      LOG("video: fullscreen window of %ls (AppUserModelID \"%ls\")\n", app.exe, app.aumid);
    }
    int playing = pRoGetActivationFactory && videoPlaying(&app, fresh);
    if (playing != last) {
      last = playing;
      PostMessageW(gWnd, WM_VIDEO_PLAYING, (WPARAM)playing, (LPARAM)w);
    }
  }
  return 0;
}

// ---- fullscreen

static bool fullscreenWindow(HWND w) {
  if (!w || !IsWindowVisible(w) || IsIconic(w) || w == gWnd) return false;
  if (IsZoomed(w) && (GetWindowLongW(w, GWL_STYLE) & WS_CAPTION)) return false;  // maximized (with an auto-hiding taskbar)
  wchar_t cls[64];
  if (GetClassNameW(w, cls, 64) && (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd")))
    return false;
  RECT r;
  MONITORINFO mi = { .cbSize = sizeof mi };
  if (!GetWindowRect(w, &r) || !GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) return false;
  return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right &&
         r.bottom >= mi.rcMonitor.bottom;
}

// Fullscreen or foreground changed: which window to check, if any.
static void videoEvaluate(void) {
  if (!gWnd) return;
  HWND fg = gVideoBacklight ? GetForegroundWindow() : NULL;
  HWND w = fullscreenWindow(fg) ? fg : NULL;
  if (w != gVideoWindow) {
    gVideoWindow = w;
    if (gVideoWake) SetEvent(gVideoWake);
  }
  if (!w) backlightOff(false);
}

// From the media session thread.
static void videoPlayingChanged(bool playing, HWND w) {
  if (w != gVideoWindow) return;  // stale
  backlightOff(playing);
}

// After loading settings, and at startup. Main thread of the running copy only.
static void videoUpdate(void) {
  if (!gWnd) return;
  if (gVideoBacklight && !gVideoWake) {
    gVideoWake = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, videoThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
  }
  APPBARDATA abd = { .cbSize = sizeof abd, .hWnd = gWnd, .uCallbackMessage = WM_APPBAR_NOTIFY };
  if (gVideoBacklight && !gAppBar) {  // for ABN_FULLSCREENAPP
    gAppBar = SHAppBarMessage(ABM_NEW, &abd) != 0;
    // Right after logging in, the taskbar may not be there yet: try again until it is.
    if (gAppBar) KillTimer(gWnd, TIMER_APPBAR);
    else SetTimer(gWnd, TIMER_APPBAR, 5000, NULL);
    LOG("video: fullscreen notifications %s\n", gAppBar ? "on" : "not available yet");
  }
  if (!gVideoBacklight && gAppBar) { SHAppBarMessage(ABM_REMOVE, &abd); gAppBar = false; }
  windowWatchUpdate();
  videoEvaluate();
}

// Quitting: the backlight back on, and the app bar away.
static void videoQuit(void) {
  gBacklightGame = false;
  backlightOff(false);
  if (gAppBar) {
    APPBARDATA abd = { .cbSize = sizeof abd, .hWnd = gWnd };
    SHAppBarMessage(ABM_REMOVE, &abd);
    gAppBar = false;
  }
}

// ---------------------------------------------------------------- keyboard backlight and gamepad games
//
// "keyboardBacklightOffForGamepadGames": while a Steam game's window is in front and
// a gamepad is connected, the keyboard backlight is off. A gamepad is a HID game
// controller or an XInput (Xbox) controller; Windows says when devices come and go
// (WM_DEVICECHANGE), and then they're counted. Input from them is never read.

static bool gGamepadBacklight = true;  // settings.yaml: keyboardBacklightOffForGamepadGames
static bool gGamepad;                  // a gamepad is connected
static int gPadSoon;                   // quick gamepad battery checks left after a device change
static wchar_t gPadName[64];           // the wireless gamepad shown in the gamepad icon ("": none)

static bool gamepadConnected(void) {
  UINT count = 0;
  if (GetRawInputDeviceList(NULL, &count, sizeof(RAWINPUTDEVICELIST)) == 0 && count) {
    RAWINPUTDEVICELIST *list = malloc(count * sizeof *list);
    if (list) {
      UINT n = GetRawInputDeviceList(list, &count, sizeof *list);
      for (UINT i = 0; i < n && n != (UINT)-1; i++) {
        if (list[i].dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info = { .cbSize = sizeof info };
        UINT size = sizeof info;
        if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &size) != (UINT)-1 &&
            info.hid.usUsagePage == HID_USAGE_PAGE_GENERIC &&
            (info.hid.usUsage == HID_USAGE_GENERIC_JOYSTICK || info.hid.usUsage == HID_USAGE_GENERIC_GAMEPAD)) {
          free(list);
          return true;
        }
      }
      free(list);
    }
  }
  static HMODULE xinput;
  typedef DWORD (WINAPI *XInputCapsFn)(DWORD, DWORD, void *);
  static XInputCapsFn caps;
  if (!xinput && (xinput = LoadLibraryW(L"xinput1_4.dll")) != NULL)
    caps = (XInputCapsFn)(void *)GetProcAddress(xinput, "XInputGetCapabilities");
  BYTE buf[64];  // XINPUT_CAPABILITIES
  for (DWORD i = 0; caps && i < 4; i++)
    if (caps(i, 0, buf) == ERROR_SUCCESS) return true;
  return false;
}

// Is the window in front one of the running Steam game's (its program is in the game's folder)?
static bool gameWindowInFront(void) {
  if (!gSteamGame || !gSteamGameDir[0]) return false;
  HWND w = GetForegroundWindow();
  DWORD pid = 0;
  wchar_t path[MAX_PATH] = L"";
  bool ok = false;
  if (w && GetWindowThreadProcessId(w, &pid)) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    DWORD n = MAX_PATH;
    if (p) {
      ok = QueryFullProcessImageNameW(p, 0, path, &n) != 0;
      CloseHandle(p);
    }
  }
  size_t len = wcslen(gSteamGameDir);
  bool front = ok && !_wcsnicmp(path, gSteamGameDir, len) && path[len] == L'\\';
  static wchar_t lastPath[MAX_PATH];
  if (gDebugOn && wcscmp(path, lastPath)) {  // the program in front changed: what it is, and whether it's the game's
    wcscpy(lastPath, path);
    LOG("window in front: %ls (%ls)\n", path[0] ? path : L"(couldn't tell)", front ? "the game's" : "not the game's");
  }
  return front;
}

// After the window in front, the running game or the gamepads changed. While a Steam game
// runs (and this is on), also every 2 seconds, in case a window change went unnoticed.
static void gamepadBacklightEvaluate(void) {
  if (!gWnd) return;
  if (gSteamGame && gGamepadBacklight && gGamepad) SetTimer(gWnd, TIMER_GAME_FRONT, 2000, NULL);
  else KillTimer(gWnd, TIMER_GAME_FRONT);
  bool want = gGamepadBacklight && gGamepad && gameWindowInFront();
  if (want != gBacklightGame) {
    LOG("keyboard backlight %s: %s\n", want ? "off" : "back on",
        want ? "the Steam game's window is in front, with a gamepad" : "no Steam game window in front with a gamepad");
    gBacklightGame = want;
    backlightUpdate();
  }
}

// Devices changed (WM_DEVICECHANGE, after a moment): count the gamepads again.
static void gamepadsChanged(void) {
  bool now = gamepadConnected();
  if (now != gGamepad) LOG("gamepad %s\n", now ? "connected" : "disconnected");
  gGamepad = now;
  gamepadBacklightEvaluate();
  padCheck();
  gPadSoon = 6;  // and every 2 seconds for a while: a controller that just connected may not report itself yet
  SetTimer(gWnd, TIMER_PAD_SOON, 2000, NULL);
}

// After loading settings, and at startup.
static void gamepadUpdate(void) {
  if (!gWnd) return;
  windowWatchUpdate();
  gamepadsChanged();
}

// ---------------------------------------------------------------- Plex Media Server library scans
//
// "plexScanOnFileChanges": Win-Helper watches the folders of Plex's libraries (read from
// the Plex Media Server on this PC) and asks Plex to scan a folder when files in it were
// added, removed or renamed, once they're complete: a file still open for writing (being
// copied or downloaded) keeps its folder's scan waiting. Changes are grouped: a folder is
// scanned a second after its last change, once nothing in it is being written.
// The server's address is localhost:32400; its token is in the registry (PlexOnlineToken).
// All of it runs on a thread of its own.

static volatile bool gPlexScan = true;  // settings.yaml: plexScanOnFileChanges
static HANDLE gPlexWake;                // settings changed

#define PLEX_MAX_LOCATIONS 32
#define PLEX_MAX_PENDING 256
typedef struct {
  wchar_t path[MAX_PATH];  // a library folder, like D:\Media\TV Shows
  char section[16];        // its library's key
  HANDLE dir, event;
  OVERLAPPED ov;
  DWORD buf[16384];        // change records (64 KB)
  bool dirty;              // something changed: scan once it settles
  ULONGLONG lastChange;
  wchar_t scan[8][MAX_PATH];  // folders to scan (more: the whole library folder)
  int scanCount;
} PlexLocation;
static PlexLocation gPlexLoc[PLEX_MAX_LOCATIONS];
static int gPlexLocCount;
typedef struct { wchar_t path[MAX_PATH]; int loc; } PlexPending;  // a new or changed file, maybe still being written
static PlexPending gPlexPending[PLEX_MAX_PENDING];
static int gPlexPendingCount;

static bool plexToken(char *token, size_t len) {
  wchar_t w[128];
  DWORD size = sizeof w;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Plex, Inc.\\Plex Media Server", L"PlexOnlineToken", RRF_RT_REG_SZ,
                   NULL, w, &size) != ERROR_SUCCESS || !w[0])
    return false;
  snprintf(token, len, "%ls", w);
  return true;
}

// GET http://127.0.0.1:32400<path> (no proxy). out: the body (free it), may be NULL.
static bool plexGet(const wchar_t *path, char **out, DWORD *status) {
  if (out) *out = NULL;
  *status = 0;
  HINTERNET s = WinHttpOpen(L"Win-Helper", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  HINTERNET c = s ? WinHttpConnect(s, L"127.0.0.1", 32400, 0) : NULL;
  HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0) : NULL;
  bool ok = false;
  if (r) WinHttpSetTimeouts(r, 2000, 2000, 5000, 10000);
  if (r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(r, NULL)) {
    DWORD size = sizeof *status;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, status, &size,
                        WINHTTP_NO_HEADER_INDEX);
    ok = true;
    if (out) {
      size_t len = 0, cap = 0;
      char *buf = NULL;
      for (DWORD avail = 0; WinHttpQueryDataAvailable(r, &avail) && avail > 0;) {
        if (len + avail + 1 > cap) {
          cap = (len + avail + 1) * 2;
          char *grown = cap < (16u << 20) ? realloc(buf, cap) : NULL;
          if (!grown) { ok = false; break; }
          buf = grown;
        }
        DWORD got = 0;
        if (!WinHttpReadData(r, buf + len, avail, &got)) { ok = false; break; }
        len += got;
      }
      if (ok) {
        if (!buf) buf = calloc(1, 1);
        else buf[len] = 0;
        *out = buf;
      } else {
        free(buf);
      }
    }
  }
  if (r) WinHttpCloseHandle(r);
  if (c) WinHttpCloseHandle(c);
  if (s) WinHttpCloseHandle(s);
  return ok;
}

// An XML attribute's value inside the tag starting at tag (entities decoded).
static bool xmlAttr(const char *tag, const char *tagEnd, const char *name, char *out, size_t len) {
  char pattern[32];
  snprintf(pattern, sizeof pattern, " %s=\"", name);
  const char *a = strstr(tag, pattern);
  if (!a || a > tagEnd) return false;
  a += strlen(pattern);
  size_t o = 0;
  for (; *a && *a != '"' && o < len - 1; a++) {
    if (*a == '&') {
      static const struct { const char *e; char c; } ents[] = { { "&amp;", '&' }, { "&quot;", '"' }, { "&apos;", '\'' },
                                                                 { "&lt;", '<' }, { "&gt;", '>' } };
      bool done = false;
      for (size_t i = 0; i < 5 && !done; i++)
        if (!strncmp(a, ents[i].e, strlen(ents[i].e))) { out[o++] = ents[i].c; a += strlen(ents[i].e) - 1; done = true; }
      if (done) continue;
    }
    out[o++] = *a;
  }
  out[o] = 0;
  return true;
}

static void plexCloseWatches(void) {
  for (int i = 0; i < gPlexLocCount; i++) {
    if (gPlexLoc[i].dir != INVALID_HANDLE_VALUE) { CancelIoEx(gPlexLoc[i].dir, NULL); CloseHandle(gPlexLoc[i].dir); }
    if (gPlexLoc[i].event) CloseHandle(gPlexLoc[i].event);
  }
  gPlexLocCount = 0;
  gPlexPendingCount = 0;
}

static void plexWatchArm(PlexLocation *l) {
  ResetEvent(l->event);
  memset(&l->ov, 0, sizeof l->ov);
  l->ov.hEvent = l->event;
  if (!ReadDirectoryChangesW(l->dir, l->buf, sizeof l->buf, TRUE,
                             FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE |
                                 FILE_NOTIFY_CHANGE_LAST_WRITE,
                             NULL, &l->ov, NULL))
    LOG("Plex: can't watch %ls\n", l->path);
}

// The library folders, from Plex. Returns false if the server can't be reached.
static bool plexLoadLibraries(void) {
  char token[128];
  if (!plexToken(token, sizeof token)) { LOG("Plex: no Plex Media Server token in the registry\n"); return false; }
  wchar_t path[256];
  _snwprintf(path, 256, L"/library/sections?X-Plex-Token=%hs", token);
  char *xml;
  DWORD status;
  if (!plexGet(path, &xml, &status) || status != 200) {
    free(xml);
    LOG("Plex: server not reachable (%lu)\n", status);
    return false;
  }
  plexCloseWatches();
  for (const char *d = xml; (d = strstr(d, "<Directory ")) != NULL;) {
    const char *dEnd = strchr(d, '>');
    const char *close = strstr(d, "</Directory>");
    char key[16];
    if (!dEnd || !xmlAttr(d, dEnd, "key", key, sizeof key)) break;
    for (const char *l = dEnd; close && (l = strstr(l, "<Location ")) != NULL && l < close;) {
      const char *lEnd = strchr(l, '>');
      char p[MAX_PATH * 3];
      if (lEnd && xmlAttr(l, lEnd, "path", p, sizeof p) && gPlexLocCount < PLEX_MAX_LOCATIONS) {
        PlexLocation *loc = &gPlexLoc[gPlexLocCount];
        memset(loc, 0, sizeof *loc);
        MultiByteToWideChar(CP_UTF8, 0, p, -1, loc->path, MAX_PATH);
        snprintf(loc->section, sizeof loc->section, "%s", key);
        loc->dir = CreateFileW(loc->path, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
        loc->event = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (loc->dir != INVALID_HANDLE_VALUE && loc->event) {
          gPlexLocCount++;
          plexWatchArm(loc);
          LOG("Plex: watching %ls (library %s)\n", loc->path, key);
        } else {
          LOG("Plex: can't open %ls\n", loc->path);
          if (loc->dir != INVALID_HANDLE_VALUE) CloseHandle(loc->dir);
          if (loc->event) CloseHandle(loc->event);
        }
      }
      l = lEnd ? lEnd : l + 1;
    }
    d = close ? close : dEnd;
  }
  free(xml);
  return true;
}

// Temporary download names, never scanned: Chrome, Firefox, Edge, qBittorrent, and so on.
static bool plexTempFile(const wchar_t *name) {
  static const wchar_t *const ext[] = { L".part", L".crdownload", L".!qb", L".!ut", L".tmp", L".partial", L".download",
                                        L".opdownload", L".filepart", L".aria2" };
  const wchar_t *base = wcsrchr(name, L'\\');
  base = base ? base + 1 : name;
  if (base[0] == L'~' || base[0] == L'.') return true;  // ~$ office locks, hidden files
  const wchar_t *dot = wcsrchr(base, L'.');
  for (size_t i = 0; dot && i < sizeof ext / sizeof *ext; i++)
    if (!_wcsicmp(dot, ext[i])) return true;
  return false;
}

static void plexAddScan(PlexLocation *l, const wchar_t *folder) {
  for (int i = 0; i < l->scanCount; i++)
    if (!_wcsicmp(l->scan[i], folder)) return;
  if (l->scanCount < 8) wcscpy(l->scan[l->scanCount++], folder);
  else { wcscpy(l->scan[0], l->path); l->scanCount = 1; }  // many folders: the whole library folder
}

// One change record: remember what to scan, and new files to wait for.
static void plexChange(int li, DWORD action, const wchar_t *rel, DWORD relLen) {
  PlexLocation *l = &gPlexLoc[li];
  wchar_t full[MAX_PATH];
  _snwprintf(full, MAX_PATH, L"%ls\\%.*ls", l->path, (int)relLen, rel);
  if (plexTempFile(full)) return;
  wchar_t folder[MAX_PATH];
  wcscpy(folder, full);
  wchar_t *slash = wcsrchr(folder, L'\\');
  if (slash && (size_t)(slash - folder) >= wcslen(l->path)) *slash = 0;  // the folder it's in (not above the library folder)
  else wcscpy(folder, l->path);
  plexAddScan(l, folder);
  l->dirty = true;
  l->lastChange = GetTickCount64();
  bool added = action == FILE_ACTION_ADDED || action == FILE_ACTION_MODIFIED || action == FILE_ACTION_RENAMED_NEW_NAME;
  if (!added) return;
  for (int i = 0; i < gPlexPendingCount; i++)
    if (!_wcsicmp(gPlexPending[i].path, full)) return;
  if (gPlexPendingCount < PLEX_MAX_PENDING) {
    wcscpy(gPlexPending[gPlexPendingCount].path, full);
    gPlexPending[gPlexPendingCount++].loc = li;
  }
}

// Is someone still writing the file? (An open that refuses other writers fails while one
// has it open: a copy or download in progress. Readers, like Plex, don't count.)
static bool plexStillWriting(const wchar_t *path) {
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return false; }
  return GetLastError() == ERROR_SHARING_VIOLATION;
}

static void plexScanNow(PlexLocation *l) {
  char token[128];
  if (!plexToken(token, sizeof token)) return;
  for (int i = 0; i < l->scanCount; i++) {
    char utf8[MAX_PATH * 3], enc[MAX_PATH * 9];
    WideCharToMultiByte(CP_UTF8, 0, l->scan[i], -1, utf8, sizeof utf8, NULL, NULL);
    size_t o = 0;
    for (const unsigned char *c = (const unsigned char *)utf8; *c && o < sizeof enc - 4; c++) {
      if (isalnum(*c) || strchr("-_.~", *c)) enc[o++] = (char)*c;
      else o += (size_t)snprintf(enc + o, sizeof enc - o, "%%%02X", *c);
    }
    enc[o] = 0;
    wchar_t path[MAX_PATH * 10];
    _snwprintf(path, MAX_PATH * 10, L"/library/sections/%hs/refresh?path=%hs&X-Plex-Token=%hs", l->section, enc, token);
    DWORD status;
    bool ok = plexGet(path, NULL, &status);
    LOG("Plex: scan %ls: %s (%lu)\n", l->scan[i], ok && status == 200 ? "requested" : "failed", status);
  }
  l->scanCount = 0;
  l->dirty = false;
}

static DWORD WINAPI plexThread(void *arg) {
  (void)arg;
  ULONGLONG nextLoad = 0;
  for (;;) {
    if (!gPlexScan) {
      plexCloseWatches();
      WaitForSingleObject(gPlexWake, INFINITE);
      nextLoad = 0;
      continue;
    }
    ULONGLONG now = GetTickCount64();
    if (now >= nextLoad) {  // libraries: at start, then hourly (new libraries); every minute while the server is away
      nextLoad = now + (plexLoadLibraries() ? 3600000 : 60000);
    }
    HANDLE wait[PLEX_MAX_LOCATIONS + 1];
    DWORD n = 0;
    wait[n++] = gPlexWake;
    for (int i = 0; i < gPlexLocCount; i++) wait[n++] = gPlexLoc[i].event;
    bool pending = gPlexPendingCount > 0;
    for (int i = 0; i < gPlexLocCount && !pending; i++) pending = gPlexLoc[i].dirty;
    DWORD timeout = pending ? 500 : (DWORD)(nextLoad > now ? nextLoad - now : 0);
    DWORD r = WaitForMultipleObjects(n, wait, FALSE, timeout);
    if (r > WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + n) {  // changes in a library folder
      int li = (int)(r - WAIT_OBJECT_0 - 1);
      PlexLocation *l = &gPlexLoc[li];
      DWORD got = 0;
      if (GetOverlappedResult(l->dir, &l->ov, &got, FALSE) && got) {
        for (FILE_NOTIFY_INFORMATION *fni = (FILE_NOTIFY_INFORMATION *)l->buf;;
             fni = (FILE_NOTIFY_INFORMATION *)((BYTE *)fni + fni->NextEntryOffset)) {
          plexChange(li, fni->Action, fni->FileName, fni->FileNameLength / sizeof(wchar_t));
          if (!fni->NextEntryOffset) break;
        }
      } else if (!got) {  // too many changes at once to list: scan the whole library folder
        plexAddScan(l, l->path);
        l->dirty = true;
        l->lastChange = GetTickCount64();
      }
      plexWatchArm(l);
    }
    // Files still being written keep their library folder waiting.
    now = GetTickCount64();
    bool writing[PLEX_MAX_LOCATIONS] = { 0 };
    for (int i = gPlexPendingCount - 1; i >= 0; i--) {
      if (plexStillWriting(gPlexPending[i].path)) writing[gPlexPending[i].loc] = true;
      else gPlexPending[i] = gPlexPending[--gPlexPendingCount];
    }
    for (int i = 0; i < gPlexLocCount; i++)
      if (gPlexLoc[i].dirty && !writing[i] && now - gPlexLoc[i].lastChange >= 1000) plexScanNow(&gPlexLoc[i]);
  }
  return 0;
}

// At startup and after loading settings.
static void plexUpdate(void) {
  if (!gWnd) return;
  if (!gPlexWake) {
    gPlexWake = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, plexThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
  } else {
    SetEvent(gPlexWake);
  }
}

// ---------------------------------------------------------------- Plex: audio stream while paused
//
// "plexKeepAudioOpenWhilePaused": Plex's player (mpv) gets audio-stream-silence=yes in
// %LOCALAPPDATA%\Plex\mpv.conf (and Plex HTPC's), so it plays silence while paused or
// seeking instead of closing the audio stream: Bluetooth headphones stay connected and
// keep the same delay, and audio doesn't drift out of sync after a pause. Only that line
// (marked with a comment) is added or removed; the rest of the file is left alone. If Plex
// isn't installed yet, its folder appearing in %LOCALAPPDATA% is watched for.

static bool gPlexAudio = true;  // settings.yaml: plexKeepAudioOpenWhilePaused
static HANDLE gLocalAppDataWatch = INVALID_HANDLE_VALUE;
#define MPV_MARK "# Added by Win-Helper (plexKeepAudioOpenWhilePaused): keeps Bluetooth audio in sync after pausing"

// Does the line set audio-stream-silence (to anything)?
static bool mpvSilenceLine(const char *line) {
  while (*line == ' ' || *line == '\t') line++;
  return !strncmp(line, "audio-stream-silence", 20);
}

// Brings one mpv.conf in line with the setting. Returns whether its folder exists.
static bool mpvFix(const wchar_t *dir) {
  if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) return false;
  wchar_t path[MAX_PATH];
  _snwprintf(path, MAX_PATH, L"%ls\\mpv.conf", dir);
  static char text[65536], out[65536 + 256];
  FILE *f = _wfopen(path, L"rb");
  size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
  if (f) fclose(f);
  text[n] = 0;
  bool has = false;  // a line setting audio-stream-silence (ours or the user's)
  for (char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
    if (mpvSilenceLine(l)) has = true;
  size_t o = 0;
  if (gPlexAudio && !has) {  // add it at the end
    memcpy(out, text, n);
    o = n;
    if (o && out[o - 1] != '\n') out[o++] = '\n';
    o += (size_t)snprintf(out + o, sizeof out - o, "%s%s\naudio-stream-silence=yes\n", o ? "\n" : "", MPV_MARK);
    LOG("Plex: audio-stream-silence added to %ls\n", path);
  } else if (!gPlexAudio && strstr(text, MPV_MARK)) {  // take out our comment and the line after it
    char *mark = strstr(text, MPV_MARK), *after = strchr(mark, '\n');
    after = after ? after + 1 : mark + strlen(mark);
    if (mpvSilenceLine(after)) {
      char *next = strchr(after, '\n');
      after = next ? next + 1 : after + strlen(after);
    }
    char *start = mark;
    if (start > text + 1 && start[-1] == '\n' && start[-2] == '\n') start--;  // and the blank line before it
    memcpy(out, text, (size_t)(start - text));
    o = (size_t)(start - text);
    size_t rest = strlen(after);
    memcpy(out + o, after, rest);
    o += rest;
    LOG("Plex: audio-stream-silence taken out of %ls\n", path);
  } else {
    return true;  // nothing to change
  }
  f = _wfopen(path, L"wb");
  if (f) {
    fwrite(out, 1, o, f);
    fclose(f);
  }
  return true;
}

// At startup, after loading settings, and when %LOCALAPPDATA% gets a new folder.
static void mpvUpdate(void) {
  if (!gWnd) return;
  const wchar_t *local = _wgetenv(L"LOCALAPPDATA");
  if (!local) return;
  wchar_t plex[MAX_PATH], htpc[MAX_PATH];
  _snwprintf(plex, MAX_PATH, L"%ls\\Plex", local);
  _snwprintf(htpc, MAX_PATH, L"%ls\\Plex HTPC", local);
  bool a = mpvFix(plex), b = mpvFix(htpc);
  // Watch for Plex being installed later (while it matters).
  bool watch = gPlexAudio && !a && !b;
  if (watch && gLocalAppDataWatch == INVALID_HANDLE_VALUE)
    gLocalAppDataWatch = FindFirstChangeNotificationW(local, FALSE, FILE_NOTIFY_CHANGE_DIR_NAME);
  if (!watch && gLocalAppDataWatch != INVALID_HANDLE_VALUE) {
    FindCloseChangeNotification(gLocalAppDataWatch);
    gLocalAppDataWatch = INVALID_HANDLE_VALUE;
  }
}

// ---------------------------------------------------------------- title bar colors
//
// Plex's windows ("plexDarkBarColor"; the code handles a list of apps) get a title bar in its color, set from
// outside the app like Mica For Everyone does, with white or black text and buttons
// (whichever is readable on that color). Windows reports each window as it's shown, so
// this costs nothing while none open.

#define MAX_TB_APPS 32
#define PLEX_DARK_BAR RGB(0x1C, 0x1C, 0x1C)  // plexDarkBarColor's title bar color
static wchar_t gTbApps[MAX_TB_APPS][64];  // program file names, like Plex.exe
static COLORREF gTbColors[MAX_TB_APPS];
static int gTbAppCount;
static HWINEVENTHOOK gTbHook;

// The app's index in titleBarColors, or -1.
static int tbAppFor(HWND w, const wchar_t *exe) {
  if (GetAncestor(w, GA_ROOT) != w || !(GetWindowLongW(w, GWL_STYLE) & WS_CAPTION)) return -1;
  for (int i = 0; i < gTbAppCount; i++)
    if (!_wcsicmp(exe, gTbApps[i])) return i;
  return -1;
}

static void tbApply(HWND w, COLORREF color) {
  double lum = 0.299 * GetRValue(color) + 0.587 * GetGValue(color) + 0.114 * GetBValue(color);
  BOOL dark = lum < 140;  // dark mode: white text and buttons
  if (FAILED(DwmSetWindowAttribute(w, 20, &dark, sizeof dark)))  // DWMWA_USE_IMMERSIVE_DARK_MODE
    DwmSetWindowAttribute(w, 19, &dark, sizeof dark);              // its number before Windows 10 20H1
  COLORREF text = dark ? RGB(255, 255, 255) : RGB(0, 0, 0);
  DwmSetWindowAttribute(w, 35, &color, sizeof color);              // DWMWA_CAPTION_COLOR (Windows 11)
  DwmSetWindowAttribute(w, 36, &text, sizeof text);                // DWMWA_TEXT_COLOR (Windows 11)
}

// A window was shown: its title bar color and icon, and Steam. Or hidden or closed: Steam.
static void CALLBACK tbEvent(HWINEVENTHOOK h, DWORD ev, HWND w, LONG obj, LONG child, DWORD thread, DWORD time) {
  (void)h; (void)thread; (void)time;
  if (!w || obj != OBJID_WINDOW || child != CHILDID_SELF) return;
  if (ev == EVENT_OBJECT_CREATE) {  // only hooked while G-Helper isn't running
    wchar_t exe[64];
    if (!gGHelperProcess && GetAncestor(w, GA_ROOT) == w && windowExe(w, exe) && !_wcsicmp(exe, L"GHelper.exe")) gHelperStarted();
    return;
  }
  if (ev != EVENT_OBJECT_SHOW) { steamWindowEvent(ev, w); return; }
  steamWindowEvent(ev, w);
  wchar_t exe[64];
  if (!windowExe(w, exe)) return;
  int app = tbAppFor(w, exe);
  if (app >= 0) {
    tbApply(w, gTbColors[app]);
    LOG("title bar color: applied to a new window\n");
  }
  iconApply(w, exe, false);
}

static BOOL CALLBACK tbEnum(HWND w, LPARAM lp) {
  (void)lp;
  wchar_t exe[64];
  int app = IsWindowVisible(w) && windowExe(w, exe) ? tbAppFor(w, exe) : -1;
  if (app >= 0) tbApply(w, gTbColors[app]);
  return TRUE;
}

// Window notifications only while something needs them: shown windows for title bar
// colors and icons, and the foreground window for icons an app has put back.
static void windowWatchUpdate(void) {
  // Shown windows; with Steam on, also hidden and closed ones (to notice Steam closing).
  // And while G-Helper isn't running, created ones (to notice it starting).
  int want = gHelperWanted() ? (gGHelperProcess ? 2 : 3) : gTbAppCount || gIconCount ? 1 : 0;
  static int have;
  if (want != have && gTbHook) { UnhookWinEvent(gTbHook); gTbHook = NULL; }
  if (want && !gTbHook)
    gTbHook = SetWinEventHook(want == 3 ? EVENT_OBJECT_CREATE : want == 2 ? EVENT_OBJECT_DESTROY : EVENT_OBJECT_SHOW,
                              want >= 2 ? EVENT_OBJECT_HIDE : EVENT_OBJECT_SHOW, NULL, tbEvent, 0, 0,
                              WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  have = gTbHook ? want : 0;
  bool fg = gIconCount || gVideoBacklight || gGamepadBacklight;
  if (fg && !gFgHook)
    gFgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, fgEvent, 0, 0,
                              WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  if (!fg && gFgHook) { UnhookWinEvent(gFgHook); gFgHook = NULL; }
}

// ---------------------------------------------------------------- Steam's maximized window
// Steam's main window (steamwebhelper.exe, titled "Steam"), shown again from the tray while
// maximized, can come back bigger than the screen; un-maximizing and maximizing it fixes it.
// With steamFixOversizedWindow, Win-Helper does that: when the window is shown, restored
// from minimized or maximized, or the screen changes (the lid), it's looked at 10 times a
// second for 3 seconds, and as soon as it's too big it's restored and maximized again.
// Twice at most each time (Windows can undo the first fix while it's still putting the
// screen back), so it can never loop. Pop-ups, friends and chat windows, Big Picture and
// games have other titles or programs: not touched.

static HWINEVENTHOOK gSwShowHook, gSwMinHook, gSwLocHook;
static DWORD gSwLocPid;     // Steam's process, whose window moves are watched
static HWND gSwWindow;      // Steam's main window, as last seen
#define SW_POLL_MS  100
#define SW_WATCH_MS 3000    // how long it's looked at
#define SW_MAX_FIXES 2      // each time
static ULONGLONG gSwSince, gSwUntil;  // looking at it: from, until (0: not)
static ULONGLONG gSwFixedAt;
static int gSwFixes;        // this time
static bool gSwBigBefore;   // too big at the last look too (not just passing through that size)
static bool gSwWasZoomed;
static HWND gSwAnimOff;     // just fixed, with its animation off: back on in a second

static bool swIsMain(HWND w) {
  wchar_t exe[64], title[16];
  if (!w || GetAncestor(w, GA_ROOT) != w || GetWindow(w, GW_OWNER)) return false;
  if (GetWindowTextW(w, title, 16) <= 0 || wcscmp(title, L"Steam")) return false;
  return windowExe(w, exe) && !_wcsicmp(exe, L"steamwebhelper.exe");
}

static void swLog(HWND w, const char *why) {
  if (!gDebugOn || !IsWindow(w)) return;
  wchar_t cls[96] = L"";
  GetClassNameW(w, cls, 96);
  RECT r = { 0 }, frame = { 0 };
  GetWindowRect(w, &r);
  DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof frame);
  MONITORINFO mi = { .cbSize = sizeof mi };
  GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
  LOG("Steam window (%s): class %ls style %08lX ex %08lX zoomed %d dpi %u window %ld,%ld-%ld,%ld frame %ld,%ld-%ld,%ld "
      "work %ld,%ld-%ld,%ld\n", why, cls, (unsigned long)GetWindowLongW(w, GWL_STYLE),
      (unsigned long)GetWindowLongW(w, GWL_EXSTYLE), IsZoomed(w), GetDpiForWindow(w), r.left, r.top, r.right, r.bottom,
      frame.left, frame.top, frame.right, frame.bottom, mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom);
}

// Maximized, and its visible part goes past the monitor's work area. A maximized window's
// visible frame (DWM's, in real pixels at any scaling) is exactly the work area; the
// invisible resize borders Windows adds outside it aren't counted. Seen with Steam
// (1920x1080, 100%, taskbar 48 px): frame 0,0-1920,1040 over a work area 0,0-1920,1032, so
// 8 px into the taskbar. Without DWM's frame: the window, less the usual border.
static bool swOversized(HWND w) {
  if (!IsZoomed(w) || IsIconic(w)) return false;
  MONITORINFO mi = { .cbSize = sizeof mi };
  if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) return false;
  RECT r, work = mi.rcWork;
  int slack = 1;  // (rounding)
  if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) {
    GetWindowRect(w, &r);
    UINT dpi = GetDpiForWindow(w);
    slack += GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi ? dpi : 96) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi ? dpi : 96);
  }
  return r.left < work.left - slack || r.top < work.top - slack || r.right > work.right + slack || r.bottom > work.bottom + slack;
}

// Steam draws its own frame, without Windows' invisible borders: maximized, its window is
// exactly the work area (0,0-1920,1032). When the screen comes back, Windows gives it the
// usual maximized size instead, 8 px bigger on each side (-8,-8-1928,1040). Un-maximizing
// and maximizing fixes it. Steam ignores gentler ways: a new frame (SWP_FRAMECHANGED), and
// setting its size to the work area. Windows' animation is off meanwhile, for less flicker.
static void swCheck(void) {
  HWND w = gSwWindow;
  ULONGLONG now = GetTickCount64();
  if (gSwAnimOff && now >= gSwFixedAt + 1000) {  // a second after fixing: the animation back on
    BOOL off = FALSE;
    if (IsWindow(gSwAnimOff)) DwmSetWindowAttribute(gSwAnimOff, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof off);
    swLog(gSwAnimOff, "a second after fixing");
    gSwAnimOff = NULL;
  }
  if (gSwUntil && (!gSwOn || !IsWindow(w) || now >= gSwUntil)) {
    if (IsWindow(w)) swLog(w, "done looking");
    gSwUntil = 0;
  }
  if (!gSwUntil) {
    if (!gSwAnimOff) KillTimer(gWnd, TIMER_STEAM_WIN);
    return;
  }
  bool big = IsWindowVisible(w) && swOversized(w), before = gSwBigBefore;
  gSwBigBefore = big;
  if (!big || !before || gSwFixes >= SW_MAX_FIXES) return;
  if (gSwFixes && now < gSwFixedAt + 300) return;  // let the last fix settle
  swLog(w, "too big");
  BOOL off = TRUE;
  HRESULT hr = DwmSetWindowAttribute(w, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof off);
  gSwFixes++;
  LOG("Steam window: bigger than the screen after %llu ms: restoring and maximizing it again (fix %d, animation off: %08lX)\n",
      now - gSwSince, gSwFixes, (unsigned long)hr);
  ShowWindow(w, SW_RESTORE);
  ShowWindow(w, SW_MAXIMIZE);
  gSwAnimOff = w;
  gSwFixedAt = GetTickCount64();
  gSwBigBefore = false;
}

// Look at the window from now on, for a while. Already looking at it: longer, but with no
// more fixes than before.
static void swWatch(HWND w) {
  ULONGLONG now = GetTickCount64();
  if (!gSwUntil || w != gSwWindow) {
    gSwFixes = 0;
    gSwBigBefore = false;
    gSwSince = now;
  }
  gSwWindow = w;
  gSwWasZoomed = IsZoomed(w);
  gSwUntil = now + SW_WATCH_MS;
  SetTimer(gWnd, TIMER_STEAM_WIN, SW_POLL_MS, NULL);
  swCheck();
}

static void CALLBACK swLocEvent(HWINEVENTHOOK h, DWORD ev, HWND w, LONG obj, LONG child, DWORD thread, DWORD time) {
  (void)h; (void)ev; (void)thread; (void)time;
  if (obj != OBJID_WINDOW || child != CHILDID_SELF || w != gSwWindow) return;
  bool zoomed = IsZoomed(w);
  bool start = zoomed && !gSwWasZoomed && !gSwUntil;  // just maximized (not by the fix: that's while looking)
  gSwWasZoomed = zoomed;
  if (start && gSwOn) swWatch(w);
}

static void CALLBACK swEvent(HWINEVENTHOOK h, DWORD ev, HWND w, LONG obj, LONG child, DWORD thread, DWORD time) {
  (void)h; (void)ev; (void)thread; (void)time;
  if (!gSwOn || obj != OBJID_WINDOW || child != CHILDID_SELF || !swIsMain(w)) return;
  DWORD pid = 0;
  GetWindowThreadProcessId(w, &pid);
  if (pid != gSwLocPid) {  // its moves, to notice it being maximized (Steam restarts its processes now and then)
    if (gSwLocHook) UnhookWinEvent(gSwLocHook);
    gSwLocHook = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, NULL, swLocEvent, pid, 0,
                                 WINEVENT_OUTOFCONTEXT);
    gSwLocPid = gSwLocHook ? pid : 0;
  }
  swWatch(w);
}

static BOOL CALLBACK swFind(HWND w, LPARAM lp) {
  if (IsWindowVisible(w) && swIsMain(w)) { *(HWND *)lp = w; return FALSE; }
  return TRUE;
}

// Woken up, the screen back on (the lid opened), the screen or the taskbar's space changed:
// look at Steam's window again if it's open.
static void swScreenChanged(const char *why) {
  if (!gSwOn || !gWnd) return;
  HWND w = NULL;
  EnumWindows(swFind, (LPARAM)&w);
  if (!w) return;
  LOG("Steam window: %s: looking at it\n", why);
  swWatch(w);
}

static void swStart(void) {  // starting, or turned on or off
  if (gSwOn) {
    if (!gSwShowHook)
      gSwShowHook = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, NULL, swEvent, 0, 0,
                                    WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (!gSwMinHook)
      gSwMinHook = SetWinEventHook(EVENT_SYSTEM_MINIMIZEEND, EVENT_SYSTEM_MINIMIZEEND, NULL, swEvent, 0, 0,
                                   WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    return;
  }
  if (gSwShowHook) { UnhookWinEvent(gSwShowHook); gSwShowHook = NULL; }
  if (gSwMinHook) { UnhookWinEvent(gSwMinHook); gSwMinHook = NULL; }
  if (gSwLocHook) { UnhookWinEvent(gSwLocHook); gSwLocHook = NULL; }
  gSwLocPid = 0;
  gSwWindow = NULL;
}

// After loading settings: watch for windows only if there are apps, and update the
// windows already open.
static void titleBarsUpdate(void) {
  if (!gWnd) return;  // not the running copy (installer, updater)
  windowWatchUpdate();
  if (gTbAppCount) EnumWindows(tbEnum, 0);
}

static bool plexDarkBar(void) {
  for (int i = 0; i < gTbAppCount; i++)
    if (!_wcsicmp(gTbApps[i], L"Plex.exe")) return true;
  return false;
}

// Plex's windows back to the title bar Windows gives them (plexDarkBarColor turned off).
static BOOL CALLBACK tbResetEnum(HWND w, LPARAM lp) {
  (void)lp;
  wchar_t exe[64];
  if (!IsWindowVisible(w) || GetAncestor(w, GA_ROOT) != w || !windowExe(w, exe) || _wcsicmp(exe, L"Plex.exe")) return TRUE;
  COLORREF none = 0xFFFFFFFF;  // DWMWA_COLOR_DEFAULT
  DwmSetWindowAttribute(w, 35, &none, sizeof none);
  DwmSetWindowAttribute(w, 36, &none, sizeof none);
  return TRUE;
}

// Tray menu: plexDarkBarColor on or off.
static void plexDarkBarToggle(void) {
  bool on = !plexDarkBar();
  gTbAppCount = 0;
  if (on) {
    wcscpy(gTbApps[0], L"Plex.exe");
    gTbColors[0] = PLEX_DARK_BAR;
    gTbAppCount = 1;
  }
  settingsSetBool("plexDarkBarColor", on);
  if (on) titleBarsUpdate();
  else { windowWatchUpdate(); EnumWindows(tbResetEnum, 0); }
}

// ---------------------------------------------------------------- uninstall
//
// From Settings > Apps ("--uninstall"): asks first, then (with admin
// rights) closes Win-Helper and removes everything it added.

static void deleteFolder(const wchar_t *dir) {
  wchar_t pattern[MAX_PATH], path[MAX_PATH];
  _snwprintf(pattern, MAX_PATH, L"%ls\\*", dir);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pattern, &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (fd.cFileName[0] == L'.') continue;
      _snwprintf(path, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) deleteFolder(path);
      else DeleteFileW(path);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir);
}

// Runs with admin rights ("--uninstall-now [pid]"): waits for that copy of Win-Helper to
// exit, closes any other, and removes everything.
static int uninstallNow(DWORD waitPid) {
  HANDLE old = waitPid ? OpenProcess(SYNCHRONIZE, FALSE, waitPid) : NULL;
  if (old) { WaitForSingleObject(old, 15000); CloseHandle(old); }
  stopRunningInstance(0);

  deleteTask();
  setRunEntry(NULL);
  if (SUCCEEDED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) shortcutsUpdate(true);  // original icons back
  const wchar_t *appData = _wgetenv(L"APPDATA");
  if (appData) {
    wchar_t path[MAX_PATH];
    _snwprintf(path, MAX_PATH, L"%ls\\Microsoft\\Windows\\Start Menu\\Programs\\Win-Helper.lnk", appData);
    DeleteFileW(path);
    _snwprintf(path, MAX_PATH, L"%ls\\Win-Helper", appData);  // settings, learned speed curve, icons
    deleteFolder(path);
  }
  RegDeleteTreeW(HKEY_LOCAL_MACHINE, UNINSTALL_KEY);

  // The program folder. If this is the installed copy it can't delete its own exe while
  // running (nor while the "--uninstall" copy shows its last message): a hidden command
  // keeps trying to remove the folder for a minute, until nothing has it open.
  wchar_t exe[MAX_PATH], dir[MAX_PATH], target[MAX_PATH], targetDir[MAX_PATH];
  if (exePath(exe, dir) && installedPath(target, targetDir)) {
    if (_wcsicmp(exe, target) != 0) {
      DeleteFileW(target);
      deleteFolder(targetDir);
    } else {
      wchar_t cmd[MAX_PATH * 2];
      _snwprintf(cmd, MAX_PATH * 2, L"cmd.exe /c for /l %%i in (1,1,60) do @(ping 127.0.0.1 -n 2 > nul & rmdir /s /q \"%ls\" 2> nul & if not exist \"%ls\" exit)", targetDir, targetDir);
      STARTUPINFOW si = { .cb = sizeof si };
      PROCESS_INFORMATION pi;
      if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
      }
    }
  }
  return 0;
}

static bool confirmUninstall(void) {
  return MessageBoxW(NULL,
    L"Uninstall Win-Helper?\n\n"
    L"This closes Win-Helper and removes it from this PC: the program, its startup task, its "
    L"Start menu shortcut, your settings, the learned pointer speed and the icons folder. "
    L"Shortcuts get their original icons back.",
    L"Uninstall Win-Helper", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND) == IDYES;
}

static void uninstallDone(int code) {
  if (code == 0)
    MessageBoxW(NULL, L"Win-Helper has been uninstalled.", L"Uninstall Win-Helper", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
  else if (code != -1)  // -1: the admin prompt was declined
    MessageBoxW(NULL, L"Win-Helper couldn't be uninstalled.", L"Uninstall Win-Helper", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
}

// "--uninstall" (Settings > Apps): ask, then uninstall with admin rights.
static int uninstallInteractive(void) {
  if (!confirmUninstall()) return 1;
  int code = isElevated() ? uninstallNow(0) : runElevated(L"--uninstall-now");
  uninstallDone(code);
  return code;
}

// ---------------------------------------------------------------- debug log
//
// Records what Win-Helper does (touchpad detection, drags, filtered jumps, learning, remapped
// shortcuts and clicks), never what you type: only remapped shortcuts are logged.

#define LOG_MAX_BYTES (16u << 20)
static CRITICAL_SECTION gLogLock;
static char *gLog;
static size_t gLogLen, gLogCap;
static bool gLogFull;
static LARGE_INTEGER gLogStart;

static void debugLog(const char *fmt, ...) {  // may be called from both threads
  char line[512];
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  int n = snprintf(line, sizeof line, "[%9.3f] ",
                   (double)(now.QuadPart - gLogStart.QuadPart) / (double)gFreq.QuadPart);
  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(line + n, sizeof line - n, fmt, ap);
  va_end(ap);
  if (m < 0) return;
  size_t len = (size_t)n + (size_t)m;
  if (len > sizeof line - 1) len = sizeof line - 1;

  EnterCriticalSection(&gLogLock);
  if (gDebugOn && !gLogFull) {
    if (gLogLen + len + 64 > LOG_MAX_BYTES) {
      const char *full = "... log full, nothing further recorded\n";
      memcpy(gLog + gLogLen, full, strlen(full));
      gLogLen += strlen(full);
      gLogFull = true;
    } else {
      if (gLogLen + len > gLogCap) {
        size_t cap = gLogCap ? gLogCap * 2 : (256u << 10);
        while (cap < gLogLen + len) cap *= 2;
        if (cap > LOG_MAX_BYTES) cap = LOG_MAX_BYTES;
        char *grown = realloc(gLog, cap);
        if (!grown) { LeaveCriticalSection(&gLogLock); return; }
        gLog = grown;
        gLogCap = cap;
      }
      memcpy(gLog + gLogLen, line, len);
      gLogLen += len;
    }
  }
  LeaveCriticalSection(&gLogLock);
}

static void logRegString(const char *label, const wchar_t *name) {
  wchar_t v[128];
  DWORD size = sizeof v;
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", name,
                   RRF_RT_REG_SZ, NULL, v, &size) == ERROR_SUCCESS)
    LOG("%s: %ls\n", label, v);
}

// Everything worth knowing at the start of a log.
static void logState(void) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  LOG("Win-Helper %s debug log, started %04d-%02d-%02d %02d:%02d:%02d\n", APP_VERSION_STR,
      t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
  logRegString("Windows", L"ProductName");
  logRegString("Windows version", L"DisplayVersion");
  logRegString("Windows build", L"CurrentBuild");
  LOG("check for updates on start: %s\n", gCheckUpdates ? "on" : "off");
  LOG("power: %s; G-Helper: %s; Steam window open: %s; Steam game: %lu\n",
      !pluggedIn() ? "on battery" : onUsbC() ? "USB-C" : "power brick",
      gHelperRunning() ? "running" : "not seen running", gSteamOpen ? "yes" : "no", gSteamGame);
  LOG("admin rights: %s, installed copy: %s, run at startup: %s\n", isElevated() ? "yes" : "no",
      isInstalledCopy() ? "yes" : "no", gRunAtStartup ? "on" : "off");
  LOG("pointer settings: touchpad cursor speed %d, mouse speed %d, enhance precision %d\n",
      gSettingsSig[0], gSettingsSig[1], gSettingsSig[2]);
  HKL hkl = GetKeyboardLayout(GetWindowThreadProcessId(GetForegroundWindow(), NULL));
  LOG("keyboard layout: %08lx\n", (unsigned long)(ULONG_PTR)hkl);
  int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  LOG("screens: %d monitor(s), desktop %d,%d %dx%d px, system DPI %u\n", GetSystemMetrics(SM_CMONITORS),
      vx, vy, GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN), GetDpiForSystem());
  if (gDeviceCount == 0) LOG("touchpads: none seen yet (touch the touchpad)\n");
  for (int i = 0; i < gDeviceCount; i++) {
    Device *d = &gDevices[i];
    int conf = 0;
    for (int k = 0; k < d->slotCount; k++) conf += d->slotHasConfidence[k];
    LOG("touchpad %d: %s, %d contact slot(s), contact count %s, palm flags on %d slot(s), %.4f x %.4f mm/unit\n",
        i, d->usable ? "usable" : "NOT usable", d->slotCount, d->hasCount ? "yes" : "no", conf,
        d->mmPerUnitX, d->mmPerUnitY);
  }
  LOG("speed curve (%d/%d ranges learned):\n", learnedBins(), LEARN_BINS);
  for (int b = 0; b < LEARN_BINS; b++)
    if (gBinMm[b] > 0)
      LOG("  %6.1f mm/s: %6.2f px/mm from %.0f mm of movement\n", binSpeed(b), gBinPx[b] / gBinMm[b], gBinMm[b]);
  LOG("settings: runAtStartup %d, admin %d\n", gRunAtStartup, gRunAsAdmin);
  AcquireSRWLockShared(&gRemapLock);
  for (int i = 0; i < gRemapCount; i++)
    LOG("  remap %s -> %s\n", gRemaps[i].fromText, gRemaps[i].toText);
  ReleaseSRWLockShared(&gRemapLock);
  LOG("--- events ---\n");
}

static void debugStart(void) {
  EnterCriticalSection(&gLogLock);
  free(gLog);
  gLog = NULL;
  gLogLen = gLogCap = 0;
  gLogFull = false;
  QueryPerformanceCounter(&gLogStart);
  gDebugOn = true;
  LeaveCriticalSection(&gLogLock);
  logState();
  trayNotify(L"Win-Helper debug mode started",
             L"Reproduce the problem, then press Esc (or choose \"Finish debug mode\" in this menu) to save the log to your desktop.");
}

static void debugFinish(void) {
  LOG("--- finished ---\n");
  EnterCriticalSection(&gLogLock);
  gDebugOn = false;
  char *log = gLog;
  size_t len = gLogLen;
  gLog = NULL;
  gLogLen = gLogCap = 0;
  LeaveCriticalSection(&gLogLock);

  wchar_t *desktop = NULL, path[MAX_PATH], name[64];
  SYSTEMTIME t;
  GetLocalTime(&t);
  _snwprintf(name, 64, L"Win-Helper debug log %04d-%02d-%02d %02d.%02d.%02d.txt",
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
  bool saved = false;
  if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Desktop, 0, NULL, &desktop))) {
    _snwprintf(path, MAX_PATH, L"%ls\\%ls", desktop, name);
    FILE *f = _wfopen(path, L"wb");
    if (f) {
      saved = fwrite(log ? log : "", 1, len, f) == len;
      fclose(f);
    }
    CoTaskMemFree(desktop);
  }
  free(log);
  wchar_t text[256];
  if (saved) _snwprintf(text, 256, L"Saved to your desktop as \"%ls\".", name);
  else _snwprintf(text, 256, L"The log couldn't be saved to your desktop.");
  trayNotify(saved ? L"Win-Helper debug log saved" : L"Win-Helper debug log not saved", text);
}

// ---------------------------------------------------------------- settings file

#define FOUND_STARTUP 1
#define FOUND_WIFI    2
#define FOUND_REMAPS  8
#define FOUND_UPDATES 16
#define FOUND_TRAY_AUDIO 32
#define FOUND_TBCOLORS 64
#define FOUND_STEAM_WIN 128
#define FOUND_STEAM   4096
#define FOUND_GAMEMODES 8192
#define FOUND_VIDEO   16384
#define FOUND_GAMEPAD 32768
#define FOUND_TRAY_PAD 65536
#define FOUND_DRAG    524288
#define FOUND_PLEX_SCAN 1048576
#define FOUND_PLEX_AUDIO 2097152
#define FOUND_SHORTCUTS 4194304
#define FOUND_WIN_CTRL 8388608
#define FOUND_PLEX_ICON 16777216
#define FOUND_STEAM_GPU 33554432
#define FOUND_CMF_LAG 67108864
#define FOUND_STEAM_LEARN 268435456
#define FOUND_ALT_CLICK 536870912
#define FOUND_ALL     (FOUND_STEAM_WIN | FOUND_WIFI | FOUND_WIN_CTRL | FOUND_PLEX_ICON | FOUND_STEAM_GPU | FOUND_CMF_LAG | FOUND_STEAM_LEARN | FOUND_ALT_CLICK | \
                       FOUND_STARTUP | FOUND_UPDATES |  FOUND_TBCOLORS | \
                       FOUND_STEAM | FOUND_VIDEO | FOUND_GAMEPAD | \
                       FOUND_DRAG | FOUND_PLEX_SCAN | FOUND_PLEX_AUDIO | FOUND_TRAY_AUDIO | FOUND_TRAY_PAD)
#define FOUND_OBSOLETE 1024  // a setting that no longer exists: rewrite the file without it

typedef struct {
  bool runAtStartup, checkUpdates;
  char remapLines[16384];  // keyboardRemaps' lines from settings.yaml (up to 1.94), for key-remaps.yaml
  char tbApps[MAX_TB_APPS][64];
  COLORREF tbColors[MAX_TB_APPS];
  int tbAppCount;
  bool steamModes, videoBacklight, gamepadBacklight, threeFingerDrag, plexScan, plexAudio, legacyTb;
  bool shortcuts, wifi, steamWin, winAsCtrl, altClick, plexIcon, steamGpu, steamLearn, cmfGameLag, trayAudio, trayPad;
  char gameNames[MAX_GAME_MODES][128];
  int gameModes[MAX_GAME_MODES];
  int gameModeCount;
  int found;          // which settings the file had: FOUND_* bits
} Settings;

static FILETIME gSettingsTime;
static wchar_t gSettingsError[256];  // a problem found before the tray icon existed
static HANDLE gSettingsWatch = INVALID_HANDLE_VALUE;


static bool settingsPath(wchar_t *path) { return dataFile(path, L"settings.yaml"); }

// ---- YAML: the subset Win-Helper needs. Top-level "name: value" lines, and "keyboardRemaps:"
// followed by indented "keys: keys" lines. # starts a comment (at the start of a line or
// after a space); values may be "double" or 'single' quoted.

static char *yamlTrim(char *t) {
  while (*t == ' ' || *t == '\t') t++;
  char *e = t + strlen(t);
  while (e > t && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
  return t;
}

// Cuts off a # comment that isn't inside quotes.
static void yamlStripComment(char *line) {
  char quote = 0;
  for (char *c = line; *c; c++) {
    if (quote) { if (*c == quote) quote = 0; continue; }
    if (*c == '"' || *c == '\'') quote = *c;
    else if (*c == '#' && (c == line || c[-1] == ' ' || c[-1] == '\t')) { *c = 0; return; }
  }
}

// Unquotes a scalar into out. false if a quote isn't closed.
static bool yamlScalar(const char *in, char *out, size_t n) {
  size_t o = 0;
  if (*in == '"' || *in == '\'') {
    char q = *in++;
    for (; *in; in++) {
      if (*in == q) {
        if (q == '\'' && in[1] == '\'') in++;  // '' is a quote inside '...'
        else { out[o] = 0; return *yamlTrim((char *)in + 1) == 0; }
      } else if (q == '"' && *in == '\\' && (in[1] == '"' || in[1] == '\\')) in++;  // other \ stay: C:\Users
      if (o + 1 < n) out[o++] = *in;
    }
    return false;
  }
  snprintf(out, n, "%s", in);
  return true;
}

// Splits "key: value" at the first colon (outside quotes) followed by a space or the end.
static bool yamlSplit(char *line, char **key, char **value) {
  char quote = 0;
  for (char *c = line; *c; c++) {
    if (quote) { if (*c == quote) quote = 0; continue; }
    if (*c == '"' || *c == '\'') quote = *c;
    else if (*c == ':' && (c[1] == 0 || c[1] == ' ' || c[1] == '\t')) {
      *c = 0;
      *key = yamlTrim(line);
      *value = yamlTrim(c + 1);
      return **key != 0;
    }
  }
  return false;
}

static bool yamlBool(const char *v, bool *out) {
  if (!_stricmp(v, "true") || !_stricmp(v, "yes") || !_stricmp(v, "on")) { *out = true; return true; }
  if (!_stricmp(v, "false") || !_stricmp(v, "no") || !_stricmp(v, "off")) { *out = false; return true; }
  return false;
}


static bool tbParseColor(const char *v, COLORREF *out) {
  const char *hex = v[0] == '#' ? v + 1 : v;
  char *end;
  unsigned long rgb = strtoul(hex, &end, 16);
  if (strlen(hex) != 6 || *end) return false;
  *out = RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
  return true;
}

// Adds one app to titleBarColors.
static bool tbAddApp(Settings *st, const char *name, COLORREF color, int lineNo, char *err, size_t errLen) {
  if (!*name) return true;
  if (st->tbAppCount >= MAX_TB_APPS) { snprintf(err, errLen, "titleBarColors can have at most %d apps (line %d)", MAX_TB_APPS, lineNo); return false; }
  snprintf(st->tbApps[st->tbAppCount], 64, "%s", name);
  st->tbColors[st->tbAppCount++] = color;
  return true;
}

// One "App.exe: "#RRGGBB"" line under titleBarColors. A color without quotes has already
// been cut off as a comment, so an empty color gets that hint.
static bool tbAddEntry(Settings *st, const char *app, const char *color, int lineNo, char *err, size_t errLen) {
  COLORREF c;
  if (!tbParseColor(color, &c)) {
    snprintf(err, errLen, "the color for %s must be like \"#202020\", with the quotes (line %d)", app, lineNo);
    return false;
  }
  return tbAddApp(st, app, c, lineNo, err, errLen);
}

static bool parseSettingsYaml(const char *text, Settings *st, char *err, size_t errLen) {
  static char buf[65536];
  snprintf(buf, sizeof buf, "%s", text);
  bool inRemaps = false, inColors = false, inBalanced = false, inGameModes = false;
  int lineNo = 0;
  for (char *line = buf, *next; line; line = next) {
    next = strchr(line, '\n');
    if (next) *next++ = 0;
    lineNo++;
    if (lineNo == 1 && (unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF) line += 3;
    yamlStripComment(line);
    bool indented = line[0] == ' ' || line[0] == '\t';
    char *content = yamlTrim(line);
    if (!*content) continue;
    bool listEntry = content[0] == '-' && (content[1] == ' ' || content[1] == 0);
    if (listEntry && inBalanced) {  // balancedModeGames:  - "Total War: SHOGUN 2"
      char name[128];
      if (!yamlScalar(yamlTrim(content + 1), name, sizeof name)) { snprintf(err, errLen, "a quote isn't closed on line %d", lineNo); return false; }
      if (name[0] && st->gameModeCount < MAX_GAME_MODES) {  // 1.33: becomes balanced in gHelperSteamGameModes
        snprintf(st->gameNames[st->gameModeCount], 128, "%s", name);
        st->gameModes[st->gameModeCount++] = GH_BALANCED;
      }
      continue;
    }
    if (listEntry && inGameModes) content = yamlTrim(content + 1);  // also accept  - "Game": balanced
    if (listEntry && inColors) content = yamlTrim(content + 1);  // also accept  - Plex.exe: "#202020"
    else if (listEntry) { snprintf(err, errLen, "line %d is a list entry (- ...), which isn't used here", lineNo); return false; }

    char *rawKey, *rawValue, key[64], value[MAX_PATH];
    if (!yamlSplit(content, &rawKey, &rawValue)) {
      bool openQuote = (content[0] == '"' || content[0] == '\'') && !strchr(content + 1, content[0]);
      snprintf(err, errLen, openQuote ? "a quote isn't closed on line %d" : "line %d should look like name: value", lineNo);
      return false;
    }
    if (!yamlScalar(rawKey, key, sizeof key) || !yamlScalar(rawValue, value, sizeof value)) {
      snprintf(err, errLen, "a quote isn't closed on line %d", lineNo);
      return false;
    }

    if ((indented || listEntry) && inGameModes) {
      int mode = modeFromName(value);
      if (mode < 0 || st->gameModeCount >= MAX_GAME_MODES) continue;  // (moving it to its own file)
      snprintf(st->gameNames[st->gameModeCount], 128, "%s", key);
      st->gameModes[st->gameModeCount++] = mode;
      continue;
    }
    if ((indented || listEntry) && inColors) {
      if (!tbAddEntry(st, key, value, lineNo, err, errLen)) return false;
      continue;
    }
    if (indented) {  // an entry under keyboardRemaps: moved to key-remaps.yaml as written
      if (!inRemaps) { snprintf(err, errLen, "line %d is indented, but isn't under keyboardRemaps", lineNo); return false; }
      size_t used = strlen(st->remapLines);
      snprintf(st->remapLines + used, sizeof st->remapLines - used, "%s: %s\n", rawKey, rawValue);
      continue;
    }

    inRemaps = inColors = inBalanced = inGameModes = false;
    if (!strcmp(key, "keyRemapsEnabled")) {
      st->found |= FOUND_OBSOLETE;  // up to 1.89: the keyboard settings are always in effect
    } else if (!strcmp(key, "keyboardWindowsKeysAsCtrl") || !strcmp(key, "keyRemapsWindowsKeysAsCtrl") || !strcmp(key, "windowsKeysAsCtrl")) {
      // Its names in 1.49-1.64 and up to 1.89: rewritten with the new one.
      if (strncmp(key, "keyboard", 8) != 0) st->found |= FOUND_OBSOLETE;
      if (!yamlBool(value, &st->winAsCtrl)) {
        snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo);
        return false;
      }
      st->found |= FOUND_WIN_CTRL;
    } else if (!strcmp(key, "keyboardShortcuts")) {
      // 1.97 only: the default remaps were built in, with this to turn them off. Now they're
      // key-remaps.yaml's first lines again (put back if this was on).
      yamlBool(value, &st->shortcuts);
      st->found |= FOUND_SHORTCUTS | FOUND_OBSOLETE;
    } else if (!strcmp(key, "threeFingerDragCheckTouchpadSettings")) {  // 1.99-1.101: the check always runs now
      st->found |= FOUND_OBSOLETE;
    } else if (!strcmp(key, "touchpadThreeFingerDrag") || !strcmp(key, "threeFingerDrag")) {
      if (key[0] == 't' && key[1] == 'h') st->found |= FOUND_OBSOLETE;  // its name up to 1.101
      if (!yamlBool(value, &st->threeFingerDrag)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_DRAG;
    } else if (!strcmp(key, "btd700DefaultMode")) {  // up to 1.58: the dongle starts in high quality by itself
      st->found |= FOUND_OBSOLETE;
    } else if (!strcmp(key, "btd700Connection")) {  // up to 1.61: the dongle chooses by itself
      st->found |= FOUND_OBSOLETE;
    } else if (!strcmp(key, "sennheiserBtd700GamingModeInSteamGames") || !strcmp(key, "sennheiserBtd700GamingModeForSteamGames") ||
               !strcmp(key, "btd700GamingModeForSteamGames")) {
      st->found |= FOUND_OBSOLETE;  // up to 1.106: no Sennheiser BTD 700 support any more
    } else if (!strcmp(key, "keyboardBacklightOffForGamepadGames") || !strcmp(key, "turnKeyboardBacklightOffForGamepadGames")) {
      if (key[0] == 't') st->found |= FOUND_OBSOLETE;  // its name up to 1.45: rewritten with the new one
      if (!yamlBool(value, &st->gamepadBacklight)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_GAMEPAD;
    } else if (!strcmp(key, "keyboardBacklightOffOnFullscreenVideoPlayback") ||
               !strcmp(key, "turnKeyboardBacklightOffOnFullscreenVideoPlayback")) {
      if (key[0] == 't') st->found |= FOUND_OBSOLETE;
      if (!yamlBool(value, &st->videoBacklight)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_VIDEO;
    } else if (!strcmp(key, "gHelperChangeModesForSteamGames") || !strcmp(key, "steamChangesGHelperModes")) {
      if (key[0] == 's') st->found |= FOUND_OBSOLETE;  // the names up to 1.66: rewritten with the new ones
      if (!yamlBool(value, &st->steamModes)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_STEAM;
    } else if (!strcmp(key, "gHelperSteamGameModes") || !strcmp(key, "steamGameModes")) {
      st->found |= FOUND_GAMEMODES | FOUND_OBSOLETE;  // up to 1.94: moved to g-helper-game-modes.yaml
      inGameModes = !*value;
    } else if (!strcmp(key, "balancedModeGames")) {  // 1.33: converted to gHelperSteamGameModes
      st->found |= FOUND_GAMEMODES | FOUND_OBSOLETE;
      inBalanced = !*value;
    } else if (!strcmp(key, "steamFixOversizedWindow")) {
      if (!yamlBool(value, &st->steamWin)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_STEAM_WIN;
    } else if (!strcmp(key, "wifiRescanWhenLost")) {
      if (!yamlBool(value, &st->wifi)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_WIFI;
    } else if (!strcmp(key, "deviceTrayIconsAudioDevice") || !strcmp(key, "deviceTrayIconsGamepad")) {
      bool audio = key[15] == 'A';
      if (!yamlBool(value, audio ? &st->trayAudio : &st->trayPad)) {
        snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo);
        return false;
      }
      st->found |= audio ? FOUND_TRAY_AUDIO : FOUND_TRAY_PAD;
    } else if (!strcmp(key, "appIconsFolder")) {  // up to 1.49: replaced by built-in icons
      st->found |= FOUND_OBSOLETE;
    } else if (!strcmp(key, "plexAppIcon") || !strcmp(key, "nothingEarphonesLowLagInSteamGames") ||
               !strcmp(key, "nothingEarphonesLowLagForSteamGames") || !strcmp(key, "cmfBudsLowLagForSteamGames")) {
      if (key[0] == 'c' || strstr(key, "ForSteam")) st->found |= FOUND_OBSOLETE;  // its names up to 1.104
      bool *flag = key[0] == 'p' ? &st->plexIcon : &st->cmfGameLag;
      if (!yamlBool(value, flag)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= key[0] == 'p' ? FOUND_PLEX_ICON : FOUND_CMF_LAG;
    } else if (!strcmp(key, "gHelperEnableGpuWhileSteamOpen") || !strcmp(key, "steamEnablesGHelperGpu")) {
      if (key[0] == 's') st->found |= FOUND_OBSOLETE;
      if (!yamlBool(value, &st->steamGpu)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_STEAM_GPU;
    } else if (!strcmp(key, "gHelperRememberModesOfSteamGames") || !strcmp(key, "gHelperRememberModesForSteamGames") ||
               !strcmp(key, "steamRemembersGHelperModes")) {
      if (strcmp(key, "gHelperRememberModesOfSteamGames")) st->found |= FOUND_OBSOLETE;  // its names up to 1.104
      if (!yamlBool(value, &st->steamLearn)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_STEAM_LEARN;
    } else if (!strcmp(key, "keyboardAltLeftClickAsRightClick") || !strcmp(key, "keyboardAltClickAsRightClick") ||
               !strcmp(key, "keyRemapsAltClickAsRightClick")) {
      if (strcmp(key, "keyboardAltLeftClickAsRightClick")) st->found |= FOUND_OBSOLETE;  // its names up to 1.97
      if (!yamlBool(value, &st->altClick)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_ALT_CLICK;
    } else if (!strcmp(key, "nothingEarphonesLowBatteryWarning") || !strcmp(key, "cmfBudsLowBatteryWarning")) {
      st->found |= FOUND_OBSOLETE;  // up to 1.102: no low battery warning any more
    } else if (!strcmp(key, "plexDarkBarColor")) {
      bool dark;
      if (!yamlBool(value, &dark)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->tbAppCount = 0;
      if (dark) tbAddApp(st, "Plex.exe", PLEX_DARK_BAR, lineNo, err, errLen);
      st->found |= FOUND_TBCOLORS;
    } else if (!strcmp(key, "plexTitleBarColor")) {  // 1.46-1.70: a color, or "" for none
      st->tbAppCount = 0;
      if (*value) tbAddApp(st, "Plex.exe", PLEX_DARK_BAR, lineNo, err, errLen);
      st->found |= FOUND_TBCOLORS | FOUND_OBSOLETE;
    } else if (!strcmp(key, "plexKeepAudioOpenWhilePaused")) {
      if (!yamlBool(value, &st->plexAudio)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_PLEX_AUDIO;
    } else if (!strcmp(key, "plexScanOnFileChanges")) {
      if (!yamlBool(value, &st->plexScan)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_PLEX_SCAN;
    } else if (!strcmp(key, "titleBarColors")) {  // up to 1.44: only its Plex.exe color is kept, as plexTitleBarColor
      if (*value && strcmp(rawValue, "{}") != 0) {
        snprintf(err, errLen, "titleBarColors (line %d) should be followed by indented lines like  Plex.exe: \"#202020\"", lineNo);
        return false;
      }
      st->found |= FOUND_OBSOLETE;
      st->legacyTb = true;
      st->tbAppCount = 0;
      inColors = !*value;
    } else if (!strcmp(key, "keyboardRemaps") || !strcmp(key, "keyRemaps")) {
      if (key[1] == 'e') st->found |= FOUND_OBSOLETE;  // its name up to 1.89
      st->found |= FOUND_REMAPS | FOUND_OBSOLETE;  // up to 1.94: moved to key-remaps.yaml
      inRemaps = !*value;
    } else if (!strcmp(key, "checkForUpdatesOnStart")) {
      if (!yamlBool(value, &st->checkUpdates)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_UPDATES;
    } else if (!strcmp(key, "runAsAdministrator")) {  // up to 1.103: always, unless the admin prompt is declined
      st->found |= FOUND_OBSOLETE;
    } else if (!strcmp(key, "runAtStartup")) {
      bool *flag = &st->runAtStartup;
      if (!yamlBool(value, flag)) { snprintf(err, errLen, "%s must be true or false (line %d)", key, lineNo); return false; }
      st->found |= FOUND_STARTUP;
    } else if (!strcmp(key, "threeFingerDragJumpThreshold")) {
      st->found |= FOUND_OBSOLETE;  // up to 1.88: jumps are now always held back
    } else {
      LOG("settings: ignoring unknown \"%s\"\n", key);
    }
  }
  if ((st->found & FOUND_STEAM) && !(st->found & FOUND_STEAM_GPU)) st->steamGpu = st->steamModes;  // 1.49: was one setting
  if (st->legacyTb && !(st->found & FOUND_TBCOLORS)) {
    int plex = -1;
    for (int i = 0; i < st->tbAppCount; i++)
      if (!_stricmp(st->tbApps[i], "Plex.exe")) plex = i;
    if (plex >= 0) {
      COLORREF c = st->tbColors[plex];
      st->tbAppCount = 1;
      snprintf(st->tbApps[0], 64, "Plex.exe");
      st->tbColors[0] = c;
    } else {
      st->tbAppCount = 0;
    }
    st->found |= FOUND_TBCOLORS;
  }
  return true;
}

// Explanations written above each setting (the file is rewritten only on first run and
// when converting from an older version; otherwise your own edits and comments stay).
// Section headings in settings.yaml.
static const char kSecGeneral[] =
  "# ======================================================================================\n"
  "# General\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecDrag[] =
  "# ======================================================================================\n"
  "# Touchpad\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecRemaps[] =
  "# ======================================================================================\n"
  "# Keyboard\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecSteamWin[] =
  "# ======================================================================================\n"
  "# Steam\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecPlex[] =
  "# ======================================================================================\n"
  "# Plex\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecCmf[] =
  "# ======================================================================================\n"
  "# Nothing/CMF earphones\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecWifi[] =
  "# ======================================================================================\n"
  "# WiFi\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecTray[] =
  "# ======================================================================================\n"
  "# Device tray icons\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecSteam[] =
  "# ======================================================================================\n"
  "# G-Helper\n"
  "# ======================================================================================\n"
  "\n";
static const char kSecBacklight[] =
  "# ======================================================================================\n"
  "# Keyboard backlight (ASUS laptops, TUF and ROG)\n"
  "# ======================================================================================\n"
  "\n";
// Above each on/off setting in settings.yaml: its tooltip text, as comment lines.
static void helpFromTip(char *out, UINT id) {
  const char *t = tipText(id);
  int len = 0, col = 0;
  out[0] = 0;
  while (t && *t) {
    while (*t == ' ') t++;
    const char *w = t;
    while (*t && *t != ' ') t++;
    int wl = (int)(t - w);
    if (col && col + 1 + wl > 90) { out[len++] = '\n'; col = 0; }
    if (!col) { out[len++] = '#'; col = 1; }
    len += sprintf(out + len, " %.*s", wl, w);
    col += 1 + wl;
  }
  if (len) sprintf(out + len, "\n");
}

static void helpInit(void);

static const char kHelpTop[] =
  "# Win-Helper settings. Changes apply as soon as you save this file. If something in it\n"
  "# is wrong, a notification says what, and the rest still applies.\n";
static char kHelpStartup[640];
static char kHelpUpdates[640];
static char kHelpDrag[640];
static char kHelpSteamGpu[640];
static char kHelpSteam[640];
static char kHelpVideo[640];
static char kHelpGamepad[640];
static char kHelpSteamLearn[640];
static const char kHelpGameModes[] =  // g-helper-game-modes.yaml
  "# Win-Helper: G-Helper performance modes for specific Steam games (while\n"
  "# gHelperChangeModesForSteamGames is true in settings.yaml). Win-Helper fills this in by\n"
  "# itself (see gHelperRememberModesOfSteamGames), and you can edit it. Changes apply as soon\n"
  "# as you save. One line per game:\n"
  "#   the game   its name in Steam (in quotes if it contains a :), or its Steam app ID.\n"
  "#              The debug log shows both when a game starts.\n"
  "#   the mode   silent, balanced, turbo, custom1 or custom2 (G-Helper's custom modes 3 and 4).\n"
  "# Like:\n"
  "#   \"Total War: SHOGUN 2\": balanced\n"
  "# Games not listed get turbo. Delete a line to make that game use turbo again.\n"
  "\n";
static char kHelpPlexIcon[640];
static char kHelpCmfLag[640];
static char kHelpPlexColor[640];
static char kHelpPlexAudio[640];
static char kHelpPlexScan[640];
static char kHelpAltClick[640];
static char kHelpWinCtrl[640];
static char kHelpTrayAudio[640];
static char kHelpTrayPad[640];
static char kHelpWifi[640];
static char kHelpSteamWin[640];
static const char kHelpRemaps[] =  // key-remaps.yaml
  "# Win-Helper key remaps: key combinations that send other keys. Changes apply as soon as\n"
  "# you save. One line per remap:\n"
  "#   the keys you press   modifiers joined with +, then one key, like Ctrl+Shift+7.\n"
  "#   the keys sent        the same way, like Delete or Win+Shift+S.\n"
  "# Like:\n"
  "#   Ctrl+D: Delete\n"
  "# Writing keys:\n"
  "#   modifiers   Ctrl, Alt, Shift, Win. In the keys you press, Win can't be used, and Ctrl\n"
  "#               also means the Windows keys while they act as Ctrl. Alt is the plain\n"
  "#               Alt key: AltGr always keeps typing its characters.\n"
  "#   keys        A-Z, 0-9, F1-F24, Delete, Backspace, Enter, Tab, Esc, Space, Left, Right,\n"
  "#               Up, Down, Home, End, PageUp, PageDown, Insert, PrintScreen, or a character\n"
  "#               that has its own key on your keyboard layout, like < or ´ (+ is written\n"
  "#               Ctrl++). Keys containing # or : need quotes: \"Ctrl+#\": Delete\n"
  "# A remap only happens with exactly those modifiers held: Ctrl+D isn't Ctrl+Shift+D.\n"
  "# Delete a line to remove that remap. With no lines, there are no remaps. Delete this file\n"
  "# to get the default remaps back.\n"
  "\n";

static void helpInit(void) {
  helpFromTip(kHelpStartup, ID_STARTUP);
  helpFromTip(kHelpUpdates, ID_AUTOUPDATE);
  helpFromTip(kHelpDrag, ID_DRAG);
  helpFromTip(kHelpSteamGpu, ID_STEAM_GPU);
  helpFromTip(kHelpSteam, ID_STEAM);
  helpFromTip(kHelpSteamLearn, ID_STEAM_LEARN);
  helpFromTip(kHelpVideo, ID_VIDEO);
  helpFromTip(kHelpGamepad, ID_GAMEPAD);
  helpFromTip(kHelpPlexIcon, ID_PLEXICON);
  helpFromTip(kHelpCmfLag, ID_CMF_GAMELAG);
  helpFromTip(kHelpPlexColor, ID_PLEXDARK);
  helpFromTip(kHelpPlexAudio, ID_PLEXAUDIO);
  helpFromTip(kHelpPlexScan, ID_PLEXSCAN);
  helpFromTip(kHelpAltClick, ID_ALTCLICK);
  helpFromTip(kHelpWinCtrl, ID_WINCTRL);
  helpFromTip(kHelpTrayAudio, ID_TRAY_AUDIO);
  helpFromTip(kHelpTrayPad, ID_TRAY_PAD);
  helpFromTip(kHelpWifi, ID_WIFI);
  helpFromTip(kHelpSteamWin, ID_STEAM_WIN);
}

// Writes a key or value, quoted only if YAML would otherwise misread it.
static void yamlPut(FILE *f, const char *text) {
  bool quote = !*text || strchr("-?:,[]{}#&*!|>'\"%@`", text[0]) || strstr(text, ": ") || strstr(text, " #") ||
               text[strlen(text) - 1] == ':' || text[0] == ' ' || text[strlen(text) - 1] == ' ';
  if (!quote) { fputs(text, f); return; }
  fputc('"', f);
  for (; *text; text++) {
    if (*text == '"' || *text == '\\') fputc('\\', f);
    fputc(*text, f);
  }
  fputc('"', f);
}

static FILETIME gRemapsTime, gModesTime;  // key-remaps.yaml and g-helper-game-modes.yaml as last read
static bool remapsPath(wchar_t *path) { return dataFile(path, L"key-remaps.yaml"); }
static bool modesPath(wchar_t *path) { return dataFile(path, L"g-helper-game-modes.yaml"); }

static void markOwnWrite(const wchar_t *path) {
  WIN32_FILE_ATTRIBUTE_DATA a;  // our own write: not a change to react to
  if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a)) return;
  wchar_t other[MAX_PATH];
  if (remapsPath(other) && !_wcsicmp(path, other)) gRemapsTime = a.ftLastWriteTime;
  else if (modesPath(other) && !_wcsicmp(path, other)) gModesTime = a.ftLastWriteTime;
  else gSettingsTime = a.ftLastWriteTime;
}

// Settings were read from settings.yaml (or set to the defaults for a new one) in this
// process: only then may the whole file be written from them. A copy of Win-Helper that
// couldn't read it would otherwise replace it with empty settings.
static bool gSettingsLoaded;

// settings.yaml is written to settings.yaml.tmp, then put in place in one step, so another
// copy of Win-Helper (or an editor) never reads a half-written file.
static FILE *settingsOpenWrite(const wchar_t *path, wchar_t *tmp) {
  _snwprintf(tmp, MAX_PATH, L"%ls.tmp", path);
  return _wfopen(tmp, L"wb");
}

static void settingsCloseWrite(FILE *f, const wchar_t *path, const wchar_t *tmp) {
  bool ok = !ferror(f);
  if (fclose(f) != 0) ok = false;
  if (ok && MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) markOwnWrite(path);
  else DeleteFileW(tmp);
}

// Before the whole file is rewritten: a copy in settings-backups (the last 10 are kept).
static void settingsBackup(const wchar_t *path) {
  if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return;
  wchar_t dir[MAX_PATH], copy[MAX_PATH], pattern[MAX_PATH];
  if (!dataFile(dir, L"settings-backups")) return;
  CreateDirectoryW(dir, NULL);
  SYSTEMTIME t;
  GetLocalTime(&t);
  _snwprintf(copy, MAX_PATH, L"%ls\\settings %04d-%02d-%02d %02d.%02d.%02d.yaml", dir, t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond);
  CopyFileW(path, copy, FALSE);
  // Keep the newest 10 (the names sort by date).
  wchar_t names[64][64];
  int count = 0;
  _snwprintf(pattern, MAX_PATH, L"%ls\\settings *.yaml", dir);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pattern, &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (count < 64 && wcslen(fd.cFileName) < 64) wcscpy(names[count++], fd.cFileName);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  for (int i = 0; i < count; i++)
    for (int j = i + 1; j < count; j++)
      if (wcscmp(names[j], names[i]) < 0) {
        wchar_t tmp[64];
        wcscpy(tmp, names[i]);
        wcscpy(names[i], names[j]);
        wcscpy(names[j], tmp);
      }
  for (int i = 0; i < count - 10; i++) {
    _snwprintf(copy, MAX_PATH, L"%ls\\%ls", dir, names[i]);
    DeleteFileW(copy);
  }
}


// Writes all current settings to settings.yaml, with the explanation at the top. Used to
// create the file and to bring a file from an older version up to date.
static void settingsWrite(void) {
  wchar_t path[MAX_PATH], tmp[MAX_PATH];
  if (!gSettingsLoaded || !settingsPath(path)) return;
  settingsBackup(path);
  FILE *f = settingsOpenWrite(path, tmp);
  if (!f) return;
  fprintf(f, "%s\n%s%srunAtStartup: %s\n\n%scheckForUpdatesOnStart: %s\n\n", kHelpTop,
          kSecGeneral, kHelpStartup, gRunAtStartup ? "true" : "false",
          kHelpUpdates, gCheckUpdates ? "true" : "false");
  fprintf(f, "%s%stouchpadThreeFingerDrag: %s\n\n", kSecDrag, kHelpDrag, gThreeFingerDrag ? "true" : "false");
  fprintf(f, "%s%skeyboardWindowsKeysAsCtrl: %s\n\n%skeyboardAltLeftClickAsRightClick: %s\n\n",
          kSecRemaps, kHelpWinCtrl, gWinAsCtrl ? "true" : "false", kHelpAltClick, gAltClick ? "true" : "false");
  fprintf(f, "%s%skeyboardBacklightOffOnFullscreenVideoPlayback: %s\n\n%skeyboardBacklightOffForGamepadGames: %s\n\n",
          kSecBacklight, kHelpVideo, gVideoBacklight ? "true" : "false", kHelpGamepad, gGamepadBacklight ? "true" : "false");
  fprintf(f, "%s%sgHelperEnableGpuWhileSteamOpen: %s\n\n%sgHelperChangeModesForSteamGames: %s\n\n%sgHelperRememberModesOfSteamGames: %s\n",
          kSecSteam, kHelpSteamGpu, gSteamGpu ? "true" : "false", kHelpSteam, gSteamModes ? "true" : "false", kHelpSteamLearn,
          gSteamLearn ? "true" : "false");
  fprintf(f, "\n%s%ssteamFixOversizedWindow: %s\n", kSecSteamWin, kHelpSteamWin, gSwOn ? "true" : "false");
  fprintf(f, "\n%s%splexKeepAudioOpenWhilePaused: %s\n\n%splexScanOnFileChanges: %s\n\n%splexDarkBarColor: %s\n\n%splexAppIcon: %s\n",
          kSecPlex, kHelpPlexAudio, gPlexAudio ? "true" : "false", kHelpPlexScan, gPlexScan ? "true" : "false", kHelpPlexColor,
          plexDarkBar() ? "true" : "false", kHelpPlexIcon, gPlexIcon ? "true" : "false");
  fprintf(f, "\n%s%snothingEarphonesLowLagInSteamGames: %s\n", kSecCmf, kHelpCmfLag, gCmfGameLag ? "true" : "false");
  fprintf(f, "\n%s%sdeviceTrayIconsAudioDevice: %s\n\n%sdeviceTrayIconsGamepad: %s\n", kSecTray, kHelpTrayAudio,
          gTrayAudio ? "true" : "false", kHelpTrayPad, gTrayPad ? "true" : "false");
  fprintf(f, "\n%s%swifiRescanWhenLost: %s\n", kSecWifi, kHelpWifi, gWifiOn ? "true" : "false");
  settingsCloseWrite(f, path, tmp);
}

// Changes one setting's value in place, keeping the rest of the file (comments, order,
// your own formatting) as it is. Falls back to rewriting the file.
static void settingsSetValue(const char *name, const char *value) {
  wchar_t path[MAX_PATH];
  if (!settingsPath(path)) return;
  static char text[65536];
  FILE *f = _wfopen(path, L"rb");
  size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
  if (f) fclose(f);
  text[n] = 0;
  if (n == 0) return;  // couldn't read it (or it's empty): don't replace it
  wchar_t tmp[MAX_PATH];
  size_t nameLen = strlen(name);
  for (char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
    if (strncmp(line, name, nameLen) != 0) continue;  // top-level lines start at column 0
    char *v = line + nameLen;
    while (*v == ' ' || *v == '\t') v++;
    if (*v != ':') continue;
    v++;
    while (*v == ' ' || *v == '\t') v++;
    size_t oldLen = strcspn(v, " \t\r\n#");
    f = settingsOpenWrite(path, tmp);
    if (!f) return;
    fwrite(text, 1, (size_t)(v - text), f);
    fputs(value, f);
    fputs(v + oldLen, f);
    settingsCloseWrite(f, path, tmp);
    return;
  }
  settingsWrite();
}

static void settingsSetBool(const char *name, bool value) { settingsSetValue(name, value ? "true" : "false"); }

static void modesWrite(void);
static size_t readSmallFile(const wchar_t *path, char *text, size_t size);

// Sets one game's line in g-helper-game-modes.yaml, leaving the rest of the file as it is.
static void settingsSetGameMode(const char *game, int mode) {
  wchar_t path[MAX_PATH], tmp[MAX_PATH];
  if (!modesPath(path)) return;
  static char text[65536], line[512], name[160];
  size_t n = readSmallFile(path, text, sizeof text);
  if (n == 0) { modesWrite(); return; }  // not there (or empty): the whole list
  char *start = NULL, *end = NULL;  // the game's line, if it's there
  for (char *l = text; *l;) {
    char *next = strchr(l, '\n');
    next = next ? next + 1 : l + strlen(l);
    snprintf(line, sizeof line, "%.*s", (int)(next - l), l);
    line[strcspn(line, "\r\n")] = 0;
    yamlStripComment(line);
    char *content = yamlTrim(line), *k, *v;
    if (content[0] == '-') content = yamlTrim(content + 1);
    if (yamlSplit(content, &k, &v) && yamlScalar(k, name, sizeof name) && !_stricmp(name, game)) {
      start = l;
      end = next;
      break;
    }
    l = next;
  }
  FILE *f = settingsOpenWrite(path, tmp);
  if (!f) return;
  if (start) fwrite(text, 1, (size_t)(start - text), f);
  else fputs(text, f);
  if (!start && n && text[n - 1] != '\n') fputc('\n', f);
  yamlPut(f, game);
  fprintf(f, ": %s\n", kModeNames[mode]);
  if (start) fputs(end, f);
  settingsCloseWrite(f, path, tmp);
}

// Applies parsed settings. userEdit: the user saved the file, so confirm the changes.
static void settingsApply(Settings *st, bool userEdit) {
  // Defaults for what the file leaves out.
  bool startupChanged = st->runAtStartup != gRunAtStartup;
  gRunAtStartup = st->runAtStartup;
  gCheckUpdates = st->checkUpdates;
  gWinAsCtrl = st->winAsCtrl;
  gAltClick = st->altClick;
  bool tbChanged = st->tbAppCount != gTbAppCount;
  for (int i = 0; i < st->tbAppCount; i++) {
    wchar_t name[64];
    _snwprintf(name, 64, L"%hs", st->tbApps[i]);
    if (i >= gTbAppCount || wcscmp(name, gTbApps[i]) || st->tbColors[i] != gTbColors[i]) tbChanged = true;
    wcscpy(gTbApps[i], name);
    gTbColors[i] = st->tbColors[i];
  }
  gTbAppCount = st->tbAppCount;
  titleBarsUpdate();
  if (tbChanged && !gTbAppCount && gWnd) EnumWindows(tbResetEnum, 0);  // turned off: Windows' own title bar
  if (st->plexIcon != gPlexIcon) {
    gPlexIcon = st->plexIcon;
    iconsUpdate();
  }
  if (st->trayAudio != gTrayAudio || st->trayPad != gTrayPad) {
    gTrayAudio = st->trayAudio;
    gTrayPad = st->trayPad;
    if (gWnd) { audioTrayUpdate(); padCheck(); }
  }
  if (st->steamWin != gSwOn) {
    gSwOn = st->steamWin;
    if (gWnd) swStart();
  }
  if (st->wifi != gWifiOn) {
    gWifiOn = st->wifi;
    wifiStart();
  }
  if (st->cmfGameLag != gCmfGameLag) {
    gCmfGameLag = st->cmfGameLag;
    if (gWnd) cmfGameUpdate();
  }
  bool steamChanged = st->steamModes != gSteamModes || st->steamGpu != gSteamGpu;
  gSteamGpu = st->steamGpu;
  gSteamLearn = st->steamLearn;
  gSteamModes = st->steamModes;
  if (steamChanged) steamUpdate();
  bool videoChanged = st->videoBacklight != gVideoBacklight;
  gVideoBacklight = st->videoBacklight;
  if (videoChanged) videoUpdate();
  bool gamepadChanged = st->gamepadBacklight != gGamepadBacklight;
  gGamepadBacklight = st->gamepadBacklight;
  if (gamepadChanged) gamepadUpdate();
  if (st->plexAudio != gPlexAudio) {
    gPlexAudio = st->plexAudio;
    mpvUpdate();
  }
  if (st->plexScan != gPlexScan) {
    gPlexScan = st->plexScan;
    plexUpdate();
  }
  if (gThreeFingerDrag && !st->threeFingerDrag && gWnd) PostMessageW(gWnd, WM_CANCEL_DRAG, 0, 0);  // turned off mid-drag
  bool tpNow = st->threeFingerDrag && !gThreeFingerDrag;  // turned on: check Windows' touchpad settings
  gThreeFingerDrag = st->threeFingerDrag;
  if (tpNow) tpCheckSoon();
  LOG("settings: runAtStartup %d, admin %d, checkForUpdatesOnStart %d, "
      "%d title bar colors, keyboardWindowsKeysAsCtrl %d\n",
      gRunAtStartup, gRunAsAdmin, gCheckUpdates, gTbAppCount, gWinAsCtrl);
  // From an older version: add missing settings (and the explanation), drop removed ones.
  // Settings added since: insert just those, keeping the user's file (and comments) as is.
  int missing = FOUND_ALL & ~st->found;
  if (missing || (st->found & FOUND_OBSOLETE)) settingsWrite();  // values kept, missing ones at their default

  if (userEdit && tbChanged) trayNotify(L"Win-Helper settings applied", gTbAppCount ? L"Plex dark title bar on." : L"Plex dark title bar off.");
  if (userEdit && startupChanged && gWnd) applyStartup();
}

static void settingsDefaults(Settings *st) {
  memset(st, 0, sizeof *st);
  st->runAtStartup = st->checkUpdates = st->steamModes = st->videoBacklight = st->gamepadBacklight = st->threeFingerDrag = st->plexScan = st->plexAudio = st->shortcuts = st->winAsCtrl = st->altClick = st->plexIcon = st->steamGpu = st->steamLearn = st->cmfGameLag = st->trayAudio = st->trayPad = st->wifi = st->steamWin = true;
  st->tbAppCount = 1;  // plexDarkBarColor: true
  snprintf(st->tbApps[0], 64, "Plex.exe");
  st->tbColors[0] = PLEX_DARK_BAR;
}


// Are all of this version's explanations in the file? (Its own comments may be anywhere.)
static bool settingsDocsCurrent(const char *text) {
  static const char *const helps[] = { kHelpTop, kHelpStartup, kHelpUpdates, kHelpDrag, kHelpPlexColor,
                                       kHelpPlexAudio, kHelpPlexScan,
                                       kHelpPlexIcon, kHelpSteamGpu, kHelpSteam, kHelpSteamLearn, kHelpVideo, kHelpGamepad,
                                       kHelpWinCtrl, kHelpAltClick, kSecGeneral, kSecDrag,
                                       kSecRemaps, kSecPlex, kSecSteam, kSecBacklight,
                                       kSecCmf, kHelpCmfLag, kSecTray, kHelpTrayAudio, kHelpTrayPad, kSecWifi, kHelpWifi, kSecSteamWin, kHelpSteamWin };
  static char plain[65536];  // without the \r an editor may have added
  size_t o = 0;
  for (const char *c = text; *c && o < sizeof plain - 1; c++)
    if (*c != '\r') plain[o++] = *c;
  plain[o] = 0;
  for (size_t i = 0; i < sizeof helps / sizeof *helps; i++)
    if (!strstr(plain, helps[i])) return false;
  return true;
}

static size_t readSmallFile(const wchar_t *path, char *text, size_t size) {
  FILE *f = _wfopen(path, L"rb");
  if (!f) return 0;
  size_t n = fread(text, 1, size - 1, f);
  fclose(f);
  text[n] = 0;
  return n;
}

// ---- the two lists, in files of their own: key-remaps.yaml and g-helper-game-modes.yaml.
// One "key: value" line each (quoted as in settings.yaml), # for comments. Created on first
// run (or from settings.yaml's lists, up to 1.94); read when they change.

// Writes a whole list file: its explanation, then the lines.
static void listWrite(const wchar_t *path, const char *help, const char *lines) {
  wchar_t tmp[MAX_PATH];
  FILE *f = settingsOpenWrite(path, tmp);
  if (!f) return;
  fputs(help, f);
  fputs(lines, f);
  settingsCloseWrite(f, path, tmp);
}

static void modesWrite(void) {
  wchar_t path[MAX_PATH], tmp[MAX_PATH];
  if (!modesPath(path)) return;
  FILE *f = settingsOpenWrite(path, tmp);
  if (!f) return;
  fputs(kHelpGameModes, f);
  for (int i = 0; i < gGameModeCount; i++) {
    yamlPut(f, gGameNames[i]);
    fprintf(f, ": %s\n", kModeNames[gGameModes[i]]);
  }
  settingsCloseWrite(f, path, tmp);
}

// Calls entry(key, value) for each "key: value" line. false (and err) for a line it can't read.
typedef bool (*ListEntryFn)(const char *key, const char *value, int lineNo, char *err, size_t errLen, void *ctx);
static bool parseList(const char *text, ListEntryFn entry, void *ctx, char *err, size_t errLen) {
  static char buf[65536];
  snprintf(buf, sizeof buf, "%s", text);
  int lineNo = 0;
  for (char *line = buf, *next; line; line = next) {
    next = strchr(line, '\n');
    if (next) *next++ = 0;
    lineNo++;
    if (lineNo == 1 && (unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF) line += 3;
    yamlStripComment(line);
    char *content = yamlTrim(line);
    if (!*content) continue;
    if (content[0] == '-' && (content[1] == ' ' || content[1] == 0)) content = yamlTrim(content + 1);  // also  - key: value
    char *rawKey, *rawValue, key[160], value[MAX_PATH];
    if (!yamlSplit(content, &rawKey, &rawValue)) {
      bool openQuote = (content[0] == '"' || content[0] == '\'') && !strchr(content + 1, content[0]);
      snprintf(err, errLen, openQuote ? "a quote isn't closed on line %d" : "line %d should look like keys: keys", lineNo);
      return false;
    }
    if (!yamlScalar(rawKey, key, sizeof key) || !yamlScalar(rawValue, value, sizeof value)) {
      snprintf(err, errLen, "a quote isn't closed on line %d", lineNo);
      return false;
    }
    if (!entry(key, value, lineNo, err, errLen, ctx)) return false;
  }
  return true;
}

typedef struct {
  Remap list[MAX_REMAPS];
  int count;
  char skipped[400];  // remaps that couldn't be used, and why
} RemapList;

static bool remapEntry(const char *key, const char *value, int lineNo, char *err, size_t errLen, void *ctx) {
  (void)err; (void)errLen;
  RemapList *r = ctx;
  char why[160];
  if (!*value) snprintf(why, sizeof why, "\"%s\": no keys to send", key);
  if (!*value || !addRemap(r->list, &r->count, key, value, why, sizeof why)) {  // skipped; the others still apply
    size_t used = strlen(r->skipped);
    snprintf(r->skipped + used, sizeof r->skipped - used, "%s%s (line %d)", used ? "; " : "", why, lineNo);
  }
  return true;
}

typedef struct {
  char names[MAX_GAME_MODES][128];
  int modes[MAX_GAME_MODES];
  int count;
} ModeList;

static bool modeEntry(const char *key, const char *value, int lineNo, char *err, size_t errLen, void *ctx) {
  ModeList *m = ctx;
  int mode = modeFromName(value);
  if (mode < 0) {
    snprintf(err, errLen, "the mode for %s must be silent, balanced, turbo, custom1 or custom2 (line %d)", key, lineNo);
    return false;
  }
  if (m->count >= MAX_GAME_MODES) { snprintf(err, errLen, "there can be at most %d games (line %d)", MAX_GAME_MODES, lineNo); return false; }
  snprintf(m->names[m->count], 128, "%s", key);
  m->modes[m->count++] = mode;
  return true;
}

// Reads a list file if it changed since *time. 1: read into text; 0: unchanged or can't be
// read right now; -1: not there.
static int listRead(const wchar_t *path, FILETIME *time, char *text, size_t size) {
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a)) return GetLastError() == ERROR_FILE_NOT_FOUND ? -1 : 0;
  if (CompareFileTime(&a.ftLastWriteTime, time) == 0) return 0;  // unchanged
  *time = a.ftLastWriteTime;
  size_t n = readSmallFile(path, text, size);
  if (n < a.nFileSizeLow) {  // being written, or locked: try again in a moment
    time->dwLowDateTime = time->dwHighDateTime = 0;
    if (gWnd) SetTimer(gWnd, TIMER_SETTINGS, 1000, NULL);
    return 0;
  }
  return 1;
}

static bool gRestoreDefaults;  // from 1.97 with keyboardShortcuts on: the defaults go back into key-remaps.yaml

// 1.97 took the default remaps out of key-remaps.yaml (they were built in, with a toggle).
// Puts back those whose keys the file doesn't have, after its explanation. Returns true if
// text changed.
static bool remapsRestoreDefaults(char *text, size_t size) {
  static char out[65536], line[512], key[64];
  char add[1024] = "";
  for (size_t i = 0; i < sizeof kDefaultRemaps / sizeof *kDefaultRemaps; i++) {
    bool there = false;
    for (char *l = text; *l && !there;) {
      char *next = strchr(l, '\n');
      next = next ? next + 1 : l + strlen(l);
      snprintf(line, sizeof line, "%.*s", (int)(next - l), l);
      line[strcspn(line, "\r\n")] = 0;
      yamlStripComment(line);
      char *content = yamlTrim(line), *k, *v;
      if (content[0] == '-' && (content[1] == ' ' || content[1] == 0)) content = yamlTrim(content + 1);
      there = yamlSplit(content, &k, &v) && yamlScalar(k, key, sizeof key) && !_stricmp(key, kDefaultRemaps[i][0]);
      l = next;
    }
    if (!there) {
      size_t used = strlen(add);
      snprintf(add + used, sizeof add - used, "%s: %s%s", kDefaultRemaps[i][0], kDefaultRemaps[i][1], strstr(text, "\r\n") ? "\r\n" : "\n");
    }
  }
  if (!add[0]) return false;
  char *at = text;  // the first line that isn't a comment or empty
  while (*at) {
    char *t = at;
    while (*t == ' ' || *t == '\t') t++;
    if (*t != '#' && *t != '\r' && *t != '\n') break;
    char *next = strchr(at, '\n');
    at = next ? next + 1 : at + strlen(at);
  }
  if (*at == 0 && at > text && at[-1] != '\n') return false;  // (no line end to add after: leave it)
  int n = snprintf(out, sizeof out, "%.*s%s%s", (int)(at - text), text, add, at);
  if (n < 0 || (size_t)n >= sizeof out) return false;
  snprintf(text, size, "%s", out);
  return true;
}

static void remapsLoad(bool userEdit) {
  static RemapList r;  // big: not on the stack
  static char text[65536];
  wchar_t path[MAX_PATH];
  if (!remapsPath(path)) return;
  memset(&r, 0, sizeof r);
  int got = listRead(path, &gRemapsTime, text, sizeof text);
  if (got == 0) return;
  if (got < 0) {  // first run (or deleted): the default remaps
    gRestoreDefaults = false;
    char lines[1024] = "";
    for (size_t i = 0; i < sizeof kDefaultRemaps / sizeof *kDefaultRemaps; i++) {
      size_t used = strlen(lines);
      snprintf(lines + used, sizeof lines - used, "%s: %s\n", kDefaultRemaps[i][0], kDefaultRemaps[i][1]);
    }
    listWrite(path, kHelpRemaps, lines);
    defaultRemaps(r.list, &r.count);
    setRemaps(r.list, r.count);
    LOG("key remaps: created key-remaps.yaml with the defaults\n");
    return;
  }
  if (gRestoreDefaults) {
    gRestoreDefaults = false;
    if (remapsRestoreDefaults(text, sizeof text)) {
      listWrite(path, "", text);
      LOG("key remaps: the default remaps put back into key-remaps.yaml\n");
    }
  }
  char err[200];
  if (!parseList(text, remapEntry, &r, err, sizeof err)) {
    LOG("key-remaps.yaml not applied: %s\n", err);
    _snwprintf(gSettingsError, 256, L"key-remaps.yaml has a mistake: %hs. Keeping the previous key remaps.", err);
    if (gWnd) { trayNotify(L"Key remaps not applied", gSettingsError); gSettingsError[0] = 0; }
    return;
  }
  setRemaps(r.list, r.count);
  LOG("key remaps: %d\n", r.count);
  if (r.skipped[0]) {
    LOG("key remaps: skipped %s\n", r.skipped);
    _snwprintf(gSettingsError, 256, L"Skipped %hs. The other key remaps are applied.", r.skipped);
    if (gWnd) { trayNotify(L"Some key remaps were skipped", gSettingsError); gSettingsError[0] = 0; }
  } else if (userEdit) {
    wchar_t msg[64];
    _snwprintf(msg, 64, L"%d key remaps active.", r.count);
    trayNotify(L"Key remaps applied", msg);
  }
}

static void modesLoad(bool userEdit) {
  static ModeList m;
  static char text[65536];
  wchar_t path[MAX_PATH];
  if (!modesPath(path)) return;
  memset(&m, 0, sizeof m);
  int got = listRead(path, &gModesTime, text, sizeof text);
  if (got == 0) return;
  if (got < 0) {  // first run (or deleted): none
    gGameModeCount = 0;
    modesWrite();
    return;
  }
  char err[200];
  if (!parseList(text, modeEntry, &m, err, sizeof err)) {
    LOG("g-helper-game-modes.yaml not applied: %s\n", err);
    _snwprintf(gSettingsError, 256, L"g-helper-game-modes.yaml has a mistake: %hs. Keeping the previous modes.", err);
    if (gWnd) { trayNotify(L"G-Helper game modes not applied", gSettingsError); gSettingsError[0] = 0; }
    return;
  }
  for (int i = 0; i < m.count; i++) {
    memcpy(gGameNames[i], m.names[i], 128);
    gGameModes[i] = m.modes[i];
  }
  gGameModeCount = m.count;
  LOG("G-Helper game modes: %d\n", m.count);
  if (userEdit) {
    wchar_t msg[64];
    _snwprintf(msg, 64, L"%d games with their own mode.", m.count);
    trayNotify(L"G-Helper game modes applied", msg);
  }
}

// Up to 1.94 the lists were in settings.yaml: they get their own files (unless those are
// already there), and settings.yaml is rewritten without them.
static void listsMigrate(const Settings *st) {
  wchar_t path[MAX_PATH];
  if ((st->found & FOUND_REMAPS) && remapsPath(path) && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
    listWrite(path, kHelpRemaps, st->remapLines);
    gRemapsTime.dwLowDateTime = gRemapsTime.dwHighDateTime = 0;  // to be read (and applied) next
    LOG("key remaps: moved from settings.yaml to key-remaps.yaml\n");
  }
  if ((st->found & FOUND_GAMEMODES) && modesPath(path) && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
    for (int i = 0; i < st->gameModeCount; i++) {
      memcpy(gGameNames[i], st->gameNames[i], 128);
      gGameModes[i] = st->gameModes[i];
    }
    gGameModeCount = st->gameModeCount;
    modesWrite();
    gModesTime.dwLowDateTime = gModesTime.dwHighDateTime = 0;
    LOG("G-Helper game modes: moved from settings.yaml to g-helper-game-modes.yaml\n");
  }
}

static void settingsFileLoad(bool userEdit);

// Loads settings.yaml and the two list files, the ones that changed since last time.
// Creates them on first run. userEdit: the user saved one.
static void settingsLoad(bool userEdit) {
  settingsFileLoad(userEdit);
  if (!gSettingsLoaded) return;  // the lists may still be in settings.yaml
  remapsLoad(userEdit);
  modesLoad(userEdit);
}

static void settingsFileLoad(bool userEdit) {
  static Settings st;  // big (the remap list): not on the stack
  static char text[65536];
  wchar_t path[MAX_PATH];
  if (!settingsPath(path)) return;
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a)) {
    if (GetLastError() != ERROR_FILE_NOT_FOUND) return;  // there, but can't be looked at right now
    settingsDefaults(&st);
    gSettingsLoaded = true;
    settingsApply(&st, false);  // first run: defaults (written by settingsApply)
    return;
  }
  if (CompareFileTime(&a.ftLastWriteTime, &gSettingsTime) == 0) return;  // unchanged
  gSettingsTime = a.ftLastWriteTime;

  size_t n = readSmallFile(path, text, sizeof text);
  if (n == 0 || n < a.nFileSizeLow) {  // couldn't read it all (being written, or locked), or emptied
    // by an editor before it writes: try again at the next change, or in a moment
    gSettingsTime.dwLowDateTime = gSettingsTime.dwHighDateTime = 0;
    if (gWnd) SetTimer(gWnd, TIMER_SETTINGS, 1000, NULL);
    LOG("settings.yaml couldn't be read (%u of %lu bytes): not applied\n", (unsigned)n, a.nFileSizeLow);
    return;
  }

  settingsDefaults(&st);
  char err[200];
  if (!parseSettingsYaml(text, &st, err, sizeof err)) {
    LOG("settings.yaml not applied: %s\n", err);
    _snwprintf(gSettingsError, 256, L"settings.yaml has a mistake: %hs. Keeping the previous settings.", err);
    if (gWnd) { trayNotify(L"Win-Helper settings not applied", gSettingsError); gSettingsError[0] = 0; }
    return;
  }
  gSettingsLoaded = true;
  if ((st.found & FOUND_SHORTCUTS) && st.shortcuts) gRestoreDefaults = true;  // from 1.97 (see remapsRestoreDefaults)
  listsMigrate(&st);
  if (!settingsDocsCurrent(text)) {  // explanations from an older version: rewritten, values kept
    LOG("settings: updating the explanations in settings.yaml\n");
    st.found |= FOUND_OBSOLETE;
  }
  settingsApply(&st, userEdit);
}

// Watches %APPDATA%\Win-Helper so saved changes apply right away.
static void settingsWatchStart(void) {
  wchar_t path[MAX_PATH];
  if (!settingsPath(path)) return;
  wchar_t *slash = wcsrchr(path, L'\\');
  if (slash) *slash = 0;
  gSettingsWatch = FindFirstChangeNotificationW(path, FALSE, FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);
}

// Opens key-remaps.yaml or g-helper-game-modes.yaml in the app set up for .yaml files,
// without admin rights: Explorer (which runs as the user) opens it on our behalf. If no app
// is set up for .yaml, Notepad.
static void listEdit(bool remaps) {
  wchar_t path[MAX_PATH], args[MAX_PATH + 4], app[MAX_PATH];
  if (!(remaps ? remapsPath(path) : modesPath(path))) return;
  settingsLoad(false);  // make sure it exists
  DWORD size = MAX_PATH;
  bool hasApp = SUCCEEDED(AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_EXECUTABLE, L".yaml", NULL, app, &size));
  _snwprintf(args, MAX_PATH + 4, L"\"%ls\"", path);
  if (hasApp) ShellExecuteW(NULL, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL);
  else ShellExecuteW(NULL, L"open", L"notepad.exe", args, NULL, SW_SHOWNORMAL);
}

// ---------------------------------------------------------------- updates
//
// "Check for updates" asks GitHub for the latest release of adamakesson/win-helper. If its
// version is higher and it has a win-helper.exe attached, that is downloaded and, after you
// confirm, started with "--update": it waits for this copy to exit, installs itself in
// Program Files the same way a first install does, and starts.

typedef struct {
  bool silent; // the automatic check: only speak up when there's an update
  int status;  // 0: up to date, 1: newer version downloaded, 2: no releases, -1: error
  char tag[32];
  wchar_t file[MAX_PATH];
  char error[160];
} UpdateResult;

// GET a URL into memory (redirects are followed). Returns false on network errors.
static bool httpGet(const wchar_t *url, bool api, char **out, size_t *outLen, DWORD *status) {
  wchar_t host[256], path[2048], agent[32];
  URL_COMPONENTS uc = { 0 };
  uc.dwStructSize = sizeof uc;
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 2048;
  if (!WinHttpCrackUrl(url, 0, 0, &uc)) return false;
  _snwprintf(agent, 32, L"Win-Helper/%hs", APP_VERSION_STR);  // GitHub requires a User-Agent

  bool ok = false;
  char *buf = NULL;
  size_t len = 0, cap = 0;
  HINTERNET s = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  HINTERNET c = s ? WinHttpConnect(s, host, uc.nPort, 0) : NULL;
  HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : NULL;
  if (r && api) WinHttpAddRequestHeaders(r, L"Accept: application/vnd.github+json", (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
  if (r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(r, NULL)) {
    DWORD code = 0, size = sizeof code;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &code, &size, WINHTTP_NO_HEADER_INDEX);
    *status = code;
    ok = true;
    for (DWORD avail = 0; WinHttpQueryDataAvailable(r, &avail) && avail > 0;) {
      if (len + avail + 1 > cap) {
        cap = (len + avail + 1) * 2;
        if (cap > (64u << 20)) { ok = false; break; }  // nothing of ours is this big
        char *grown = realloc(buf, cap);
        if (!grown) { ok = false; break; }
        buf = grown;
      }
      DWORD got = 0;
      if (!WinHttpReadData(r, buf + len, avail, &got)) { ok = false; break; }
      len += got;
    }
  }
  if (r) WinHttpCloseHandle(r);
  if (c) WinHttpCloseHandle(c);
  if (s) WinHttpCloseHandle(s);
  if (!ok) { free(buf); return false; }
  if (!buf) buf = calloc(1, 1);
  else buf[len] = 0;
  *out = buf;
  *outLen = len;
  return true;
}

// The string value after "key": at or after *from (advanced past it). JSON escapes are
// only unescaped for "\/", which is all GitHub uses in these fields.
static bool jsonValue(const char **from, const char *key, char *out, size_t n) {
  char pattern[64];
  snprintf(pattern, sizeof pattern, "\"%s\"", key);
  const char *k = strstr(*from, pattern);
  if (!k) return false;
  const char *v = strchr(k + strlen(pattern), '"');
  if (!v) return false;
  size_t o = 0;
  for (v++; *v && *v != '"'; v++) {
    if (*v == '\\' && v[1]) v++;
    if (o + 1 < n) out[o++] = *v;
  }
  out[o] = 0;
  *from = v;
  return true;
}

// Compares "v1.10" with "1.9" etc.: negative, 0 or positive like strcmp.
static int compareVersions(const char *a, const char *b) {
  while (*a && !(*a >= '0' && *a <= '9')) a++;
  while (*b && !(*b >= '0' && *b <= '9')) b++;
  while (*a || *b) {
    long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
    if (x != y) return x < y ? -1 : 1;
    if (*a == '.') a++;
    if (*b == '.') b++;
    if (!(*a >= '0' && *a <= '9') && !(*b >= '0' && *b <= '9')) break;
  }
  return 0;
}

static DWORD WINAPI updateThread(LPVOID silent) {
  UpdateResult *res = calloc(1, sizeof *res);
  if (!res) { gUpdateBusy = false; return 0; }
  res->silent = silent != NULL;
  char *body = NULL;
  size_t len = 0;
  DWORD status = 0;
  if (!httpGet(UPDATE_API, true, &body, &len, &status)) {
    res->status = -1;
    snprintf(res->error, sizeof res->error, "couldn't reach GitHub (are you online?)");
  } else if (status == 404) {
    res->status = 2;
  } else if (status != 200) {
    res->status = -1;
    snprintf(res->error, sizeof res->error, "GitHub answered with error %lu", (unsigned long)status);
  } else {
    const char *p = body;
    char url[1024] = "", candidate[1024];
    if (!jsonValue(&p, "tag_name", res->tag, sizeof res->tag)) {
      res->status = -1;
      snprintf(res->error, sizeof res->error, "unexpected answer from GitHub");
    } else if (compareVersions(res->tag, APP_VERSION_STR) <= 0) {
      res->status = 0;
    } else {
      p = body;
      while (jsonValue(&p, "browser_download_url", candidate, sizeof candidate)) {
        size_t n = strlen(candidate);
        if (n >= 15 && _stricmp(candidate + n - 15, "/win-helper.exe") == 0) { strcpy(url, candidate); break; }
      }
      if (!*url) {
        res->status = -1;
        snprintf(res->error, sizeof res->error, "release %s has no win-helper.exe attached", res->tag);
      }
    }
    LOG("update check: latest %s, running %s\n", res->tag, APP_VERSION_STR);
    if (*url) {
      wchar_t wurl[1024];
      MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 1024);
      char *exe = NULL;
      size_t exeLen = 0;
      if (!httpGet(wurl, false, &exe, &exeLen, &status) || status != 200) {
        res->status = -1;
        snprintf(res->error, sizeof res->error, "the download of %s failed", res->tag);
      } else if (exeLen < 20000 || exe[0] != 'M' || exe[1] != 'Z') {  // not a Windows program
        res->status = -1;
        snprintf(res->error, sizeof res->error, "the download of %s isn't a valid win-helper.exe", res->tag);
      } else {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        _snwprintf(res->file, MAX_PATH, L"%lswin-helper-update-%hs.exe", tmp, res->tag);
        FILE *f = _wfopen(res->file, L"wb");
        bool written = f && fwrite(exe, 1, exeLen, f) == exeLen;
        if (f) fclose(f);
        res->status = written ? 1 : -1;
        if (!written) snprintf(res->error, sizeof res->error, "the update couldn't be saved");
      }
      free(exe);
    }
  }
  free(body);
  PostMessageW(gWnd, WM_UPDATE_RESULT, 0, (LPARAM)res);
  return 0;
}

static void updateCheck(bool silent) {
  if (gUpdateBusy) return;
  gUpdateBusy = true;
  HANDLE t = CreateThread(NULL, 0, updateThread, silent ? (LPVOID)1 : NULL, 0, NULL);
  if (t) CloseHandle(t);
  else gUpdateBusy = false;
}

// Starts the downloaded update with "--update"; it takes over once we've quit.
static void startUpdate(const wchar_t *file) {
  wchar_t params[32];
  _snwprintf(params, 32, L"--update %lu", GetCurrentProcessId());
  SHELLEXECUTEINFOW sei = { 0 };
  sei.cbSize = sizeof sei;
  sei.lpVerb = L"runas";  // admin rights for Program Files (no prompt if already elevated)
  sei.lpFile = file;
  sei.lpParameters = params;
  sei.nShow = SW_HIDE;
  if (ShellExecuteExW(&sei)) quit();
}

// The automatic check found (and downloaded) an update, and you chose to install it.
static void updateInstallPending(void) {
  if (!gPendingTag[0]) return;
  if (GetFileAttributesW(gPendingFile) == INVALID_FILE_ATTRIBUTES) {  // download went missing: fetch again
    gPendingTag[0] = 0;
    updateCheck(false);
    return;
  }
  startUpdate(gPendingFile);
}

static void updateResult(UpdateResult *res) {
  gUpdateBusy = false;
  wchar_t msg[256];
  if (res->silent) {  // automatic check: only an available update is worth a notification
    LOG("automatic update check: status %d %s %s\n", res->status, res->tag, res->error);
    if (res->status == 1) {
      snprintf(gPendingTag, sizeof gPendingTag, "%s", res->tag);
      wcscpy(gPendingFile, res->file);
      _snwprintf(msg, 256, L"Click here to install it, or choose \"Install Win-Helper %hs\" in the tray menu.",
                 res->tag[0] == 'v' ? res->tag + 1 : res->tag);
      wchar_t title[64];
      _snwprintf(title, 64, L"Win-Helper %hs is available", res->tag[0] == 'v' ? res->tag + 1 : res->tag);
      trayNotify(title, msg);
    }
    free(res);
    return;
  }
  if (res->status == 0) {
    _snwprintf(msg, 256, L"You have the latest version, %hs.", APP_VERSION_STR);
    trayNotify(L"Win-Helper is up to date", msg);
  } else if (res->status == 2) {
    trayNotify(L"No Win-Helper releases yet", L"There are no published releases on GitHub to update from.");
  } else if (res->status < 0) {
    _snwprintf(msg, 256, L"The update check failed: %hs.", res->error);
    trayNotify(L"Win-Helper update failed", msg);
  } else {
    _snwprintf(msg, 256, L"Win-Helper %hs is available (you have %hs).\n\nInstall it now?", res->tag, APP_VERSION_STR);
    if (MessageBoxW(gWnd, msg, L"Win-Helper update", MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) == IDYES) {
      startUpdate(res->file);
    } else {
      DeleteFileW(res->file);
    }
  }
  free(res);
}

static void flagFile(const wchar_t *name, bool set) {
  wchar_t path[MAX_PATH];
  if (!dataFile(path, name)) return;
  if (set) writeUtf16(path, L"");
  else DeleteFileW(path);
}

static bool takeFlag(const wchar_t *name) {
  wchar_t path[MAX_PATH];
  if (!dataFile(path, name) || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return false;
  DeleteFileW(path);
  return true;
}

// A file named check-for-updates in %APPDATA%\Win-Helper, put there right after a release:
// the same check as "Check for updates" in the tray menu. The file is only a signal: what's
// in it isn't read, and installing is still asked. Called when something in the folder
// changed; start: just started, where an old one only goes (there's a check then anyway).
static void updateSignal(bool start) {
  wchar_t path[MAX_PATH];
  if (!dataFile(path, L"check-for-updates") || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return;
  if (!start && gUpdateBusy) { SetTimer(gWnd, TIMER_SETTINGS, 1000, NULL); return; }  // a check is running: after it
  if (!DeleteFileW(path)) {  // still being written? (never check without deleting it: that would repeat)
    static int tries;
    if (!start && ++tries < 10) SetTimer(gWnd, TIMER_SETTINGS, 1000, NULL);
    return;
  }
  if (start) return;
  LOG("update check: asked for by the check-for-updates file\n");
  updateCheck(false);
}

// Runs from the downloaded exe ("--update <pid>"), with admin rights.
static int applyUpdate(DWORD oldPid) {
  HANDLE old = oldPid ? OpenProcess(SYNCHRONIZE, FALSE, oldPid) : NULL;
  if (old) { WaitForSingleObject(old, 15000); CloseHandle(old); }
  int code = installTask(NULL, 0);  // also reads settings.yaml
  if (code == 0) {
    wchar_t target[MAX_PATH], targetDir[MAX_PATH];
    if (installedPath(target, targetDir)) setTaskMarker(gRunAsAdmin ? target : NULL, gRunAtStartup);
    setInstallDeclined(false);
    flagFile(L"just-updated", true);
  } else {
    flagFile(L"update-failed", true);
  }
  launchInstalled();
  return code;
}

// Earlier downloads in %TEMP% (an update can't delete itself while running).
static void cleanUpdateDownloads(void) {
  wchar_t tmp[MAX_PATH], pattern[MAX_PATH], path[MAX_PATH], self[MAX_PATH];
  GetModuleFileNameW(NULL, self, MAX_PATH);
  GetTempPathW(MAX_PATH, tmp);
  static const wchar_t *const names[1] = { L"win-helper-update-*.exe" };
  for (int i = 0; i < 1; i++) {
    _snwprintf(pattern, MAX_PATH, L"%ls%ls", tmp, names[i]);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      _snwprintf(path, MAX_PATH, L"%ls%ls", tmp, fd.cFileName);
      if (_wcsicmp(path, self) != 0) DeleteFileW(path);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
}

// ---------------------------------------------------------------- Nothing/CMF earphones
//
// Nothing and CMF earbuds and headphones have a control channel: a Bluetooth serial
// (RFCOMM) service, UUID aeac4a03-dff5-498f-843a-34487cf133eb, used by the Nothing X app.
// While one is connected to this PC (found by its name: "CMF ...", "Nothing ...", or the
// older "Ear (...)"), a thread of its own keeps it open: battery levels for the tray menu,
// its tooltip and its icon, and the noise cancellation and low lag mode
// items (shown only once the device has reported them). "nothingEarphonesLowLagInSteamGames"
// turns low lag mode on during Steam games.
// The protocol, as worked out by others (ear-web, ear-tray, cmfpc): frames
//   55 60 01 | command (2, LE) | payload length (2, LE) | operation ID | payload | CRC-16/MODBUS (2, LE)
// The buds don't put a CRC on their own frames. A reply has the request's command with the top bit cleared (C007 -> 4007); the buds
// also send some by themselves when something changes (E001 battery, E003 noise control).
// Winsock's Bluetooth sockets don't reach this service on some earbuds, so the connection
// uses WinRT's StreamSocket, as ear-tray does: the service name is built from the two
// Bluetooth addresses and the UUID.

static bool gCmfGameLag = true;  // settings.yaml: nothingEarphonesLowLagInSteamGames

typedef struct {
  bool connected;
  wchar_t name[64];
  int left, right, box, single;     // battery %, -1 not known (single: headphones)
  bool leftCharging, rightCharging, boxCharging, singleCharging;
  int anc;                          // CMF_ANC_*, -1 not known
  int lag;                          // 0/1, -1 not known
} CmfState;
#define CMF_ANC_ON 0
#define CMF_ANC_TRANSPARENCY 1
#define CMF_ANC_OFF 2
static CmfState gCmf;
static SRWLOCK gCmfLock = SRWLOCK_INIT;
static HANDLE gCmfWake;  // devices changed, or something to send
#define CMF_QUEUE 16
static BYTE gCmfQueue[CMF_QUEUE][32];
static int gCmfQueueLen[CMF_QUEUE], gCmfQueueCount;
static bool gCmfLagByUs, gCmfLagUserOff;  // low lag turned on here for a game; turned off by hand during it

static CmfState cmfState(void) {
  AcquireSRWLockShared(&gCmfLock);
  CmfState s = gCmf;
  ReleaseSRWLockShared(&gCmfLock);
  return s;
}

static USHORT cmfCrc(const BYTE *p, int n) {
  USHORT crc = 0xFFFF;
  for (int i = 0; i < n; i++) {
    crc ^= p[i];
    for (int b = 0; b < 8; b++) crc = (crc & 1) ? (USHORT)((crc >> 1) ^ 0xA001) : (USHORT)(crc >> 1);
  }
  return crc;
}

// Queues a frame for the buds thread to send. Any thread.
static void cmfSend(USHORT command, const BYTE *payload, int len) {
  static BYTE op;
  BYTE f[32];
  int n = 0;
  f[n++] = 0x55; f[n++] = 0x60; f[n++] = 0x01;
  f[n++] = (BYTE)command; f[n++] = (BYTE)(command >> 8);
  f[n++] = (BYTE)len; f[n++] = 0;
  f[n++] = ++op ? op : ++op;
  for (int i = 0; i < len && n < 28; i++) f[n++] = payload[i];
  USHORT crc = cmfCrc(f, n);
  f[n++] = (BYTE)crc; f[n++] = (BYTE)(crc >> 8);
  AcquireSRWLockExclusive(&gCmfLock);
  if (gCmfQueueCount < CMF_QUEUE) {
    memcpy(gCmfQueue[gCmfQueueCount], f, n);
    gCmfQueueLen[gCmfQueueCount++] = n;
  }
  ReleaseSRWLockExclusive(&gCmfLock);
  if (gCmfWake) SetEvent(gCmfWake);
}

static void cmfQuery(USHORT command) { cmfSend(command, NULL, 0); }

static void cmfQueryAll(void) {
  cmfQuery(0xC007);  // battery
  cmfQuery(0xC01E);  // noise control
  cmfQuery(0xC041);  // low lag mode
}

// Tray menu actions (main thread). The state is updated when the buds confirm it.
// After a change from here: the buds answer a question right away with the old state and
// don't announce the new one, so it's shown as set and asked again 2 seconds later.
static volatile DWORD gCmfRequeryAt;  // tick count; 0: nothing to ask again

static void cmfSetAnc(int mode) {
  static const BYTE wire[3] = { 0x01, 0x07, 0x05 };
  BYTE p[3] = { 0x01, wire[mode], 0x00 };
  cmfSend(0xF00F, p, 3);
  AcquireSRWLockExclusive(&gCmfLock);
  gCmf.anc = mode;
  ReleaseSRWLockExclusive(&gCmfLock);
  gCmfRequeryAt = GetTickCount() + 2000;
  LOG("CMF Buds: noise control %d\n", mode);
}

static void cmfSetLag(bool on) {
  BYTE p[2] = { on ? 1 : 2, 0 };
  cmfSend(0xF040, p, 2);
  AcquireSRWLockExclusive(&gCmfLock);
  gCmf.lag = on;
  ReleaseSRWLockExclusive(&gCmfLock);
  gCmfRequeryAt = GetTickCount() + 2000;
  LOG("CMF Buds: low lag mode %d\n", on);
}

// Low lag mode for Steam games: on while a game runs (unless turned off by hand during
// it), back off when it ends if it was turned on here. Main thread: game changes, the
// buds connecting or reporting their state, the setting changing.
static void cmfGameUpdate(void) {
  CmfState s = cmfState();
  bool want = gSteamGame && gCmfGameLag;
  if (!gSteamGame) gCmfLagUserOff = false;
  if (!s.connected || s.lag < 0) return;
  if (want && !gCmfLagByUs && !gCmfLagUserOff && s.lag == 0) {
    gCmfLagByUs = true;
    cmfSetLag(true);
  } else if (!want && gCmfLagByUs) {
    gCmfLagByUs = false;
    if (s.lag == 1) cmfSetLag(false);
  }
}

// Tray menu: low lag mode by hand.
static void cmfToggleLag(void) {
  CmfState s = cmfState();
  bool on = s.lag != 1;
  if (!on && gSteamGame) gCmfLagUserOff = true;  // left off until the game ends
  gCmfLagByUs = false;
  cmfSetLag(on);
}

// "L 80% · R 75% · C 40% (charging)", or for headphones "Battery 80%"
static void cmfBatteryText(const CmfState *s, wchar_t *out, size_t n) {
  if (s->left < 0 && s->right < 0 && s->single >= 0) {
    _snwprintf(out, n, L"Battery %d%%%ls", s->single, s->singleCharging ? L" (charging)" : L"");
    return;
  }
  wchar_t part[3][40];
  const int levels[3] = { s->left, s->right, s->box };
  const bool charging[3] = { s->leftCharging, s->rightCharging, s->boxCharging };
  static const wchar_t *const names[3] = { L"L", L"R", L"C" };
  for (int i = 0; i < 3; i++) {
    if (levels[i] < 0) _snwprintf(part[i], 40, L"%ls \x2013", names[i]);
    else _snwprintf(part[i], 40, L"%ls %d%%%ls", names[i], levels[i], charging[i] ? L" (charging)" : L"");
  }
  if (s->box < 0) _snwprintf(out, n, L"%ls \x00B7 %ls", part[0], part[1]);  // the case only when it reports
  else _snwprintf(out, n, L"%ls \x00B7 %ls \x00B7 %ls", part[0], part[1], part[2]);
}

// ---- the audio device icon: a second tray icon, shown while Nothing/CMF earphones are
// connected (and deviceTrayIconsAudioDevice is on), with their controls in its menu

static NOTIFYICONDATAW gAudioNid;
static bool gAudioShown;
static HICON gAudioIcon;

static int gAudioIconKey = -2;  // what gAudioIcon shows: battery level, -1 none; +1000 on a light taskbar

// Headphones, white or black to suit the taskbar. With a battery level (0-100), also 5
// battery dots under them, and the whole icon yellow at 20% or less, red at 10% or less.
static HICON makeDeviceIcon(int darkRes, int level) {  // darkRes: the icon for a dark taskbar; +1 for a light one
  int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
  bool light = lightTaskbar();
  int res = light ? darkRes + 1 : darkRes;
  if (level < 0) {
    HICON icon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(res), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
    return icon ? icon : LoadIconW(NULL, IDI_APPLICATION);
  }
  DWORD *px = calloc((size_t)size * size, sizeof *px);  // BGRA, top row first
  if (!px) return NULL;
  // The headphones as in the plain icon, 1 pixel higher (an empty row above the dots).
  HICON plain = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(res), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
  ICONINFO ii;
  if (plain && GetIconInfo(plain, &ii)) {
    BITMAPINFO bi = { 0 };
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(NULL);
    GetDIBits(dc, ii.hbmColor, 0, size, px, &bi, DIB_RGB_COLORS);
    ReleaseDC(NULL, dc);
    memmove(px, px + size, (size_t)size * (size - 1) * sizeof *px);  // up one row
    memset(px + (size_t)size * (size - 1), 0, size * sizeof *px);
    DeleteObject(ii.hbmColor);
    DeleteObject(ii.hbmMask);
  }
  if (plain) DestroyIcon(plain);
  // Low battery: the whole icon yellow or red (the headphones keep their edges' alpha).
  DWORD color = level <= 10 ? 0xFFE81123 : level <= 20 ? 0xFFFFB900 : light ? 0xFF000000 : 0xFFFFFFFF;
  if (level <= 20)
    for (int i = 0; i < size * size; i++)
      if (px[i] >> 24) px[i] = (px[i] & 0xFF000000) | (color & 0x00FFFFFF);
  // The battery: 5 dots in the empty rows under the headphones, as big as they fit, each
  // 20%; the dot for the last stretch at half strength while that's 10% or less.
  int last = size - 1;
  while (last > 0) {  // the headphones' lowest row
    bool any = false;
    for (int x = 0; x < size && !any; x++) any = (px[last * size + x] >> 24) != 0;
    if (any) break;
    last--;
  }
  int d = size - 2 - last;  // the free rows, less one between
  if (d < 1) d = 1;
  while (d > 1 && 5 * d + 4 * (d / 2 > 1 ? d / 2 : 1) > size - 2) d--;  // five across, within the width
  int gap = d / 2 > 1 ? d / 2 : 1, total = 5 * d + 4 * gap, x0 = (size - total) / 2;
  int full = level / 20, rest = level - full * 20;
  for (int i = 0; i < 5; i++) {
    DWORD c;
    if (i < full || (i == full && rest > 10)) c = color;
    else if (i == full && rest > 0) c = (color & 0x00FFFFFF) | 0x80000000;
    else continue;
    for (int y = size - d; y < size; y++)
      for (int x = x0 + i * (d + gap); x < x0 + i * (d + gap) + d; x++)
        if (x >= 0 && x < size) px[y * size + x] = c;
  }
  // As an icon (32-bit color with alpha; an empty mask).
  BITMAPV5HEADER bh = { 0 };
  bh.bV5Size = sizeof bh;
  bh.bV5Width = size;
  bh.bV5Height = -size;
  bh.bV5Planes = 1;
  bh.bV5BitCount = 32;
  bh.bV5Compression = BI_BITFIELDS;
  bh.bV5RedMask = 0x00FF0000;
  bh.bV5GreenMask = 0x0000FF00;
  bh.bV5BlueMask = 0x000000FF;
  bh.bV5AlphaMask = 0xFF000000;
  void *bits = NULL;
  HDC dc = GetDC(NULL);
  HBITMAP color32 = CreateDIBSection(dc, (BITMAPINFO *)&bh, DIB_RGB_COLORS, &bits, NULL, 0);
  ReleaseDC(NULL, dc);
  HICON icon = NULL;
  if (color32 && bits) {
    memcpy(bits, px, (size_t)size * size * 4);
    BYTE *maskBits = calloc((size_t)((size + 15) / 16 * 2) * size, 1);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, maskBits);
    ICONINFO out = { TRUE, 0, 0, mask, color32 };
    icon = CreateIconIndirect(&out);
    DeleteObject(mask);
    free(maskBits);
  }
  if (color32) DeleteObject(color32);
  free(px);
  return icon ? icon : LoadIconW(NULL, IDI_APPLICATION);
}

// The level the icon shows: the lower earbud's (the one that runs out first), or the
// headphones'; -1 if none is known.
static int audioIconLevel(const CmfState *s) {
  if (!s->connected) return -1;
  if (s->left >= 0 && s->right >= 0) return s->left < s->right ? s->left : s->right;
  if (s->left >= 0) return s->left;
  if (s->right >= 0) return s->right;
  return s->single;
}

static void audioTrayUpdate(void) {
  if (!gWnd) return;
  CmfState s = cmfState();
  if (!s.connected || !gTrayAudio) {
    if (gAudioShown) Shell_NotifyIconW(NIM_DELETE, &gAudioNid);
    gAudioShown = false;
    return;
  }
  int level = audioIconLevel(&s), key = level + (lightTaskbar() ? 1000 : 0);
  if (!gAudioIcon || key != gAudioIconKey) {
    HICON old = gAudioIcon;
    gAudioIcon = makeDeviceIcon(4, level);
    gAudioIconKey = key;
    if (old) DestroyIcon(old);
  }
  gAudioNid.cbSize = sizeof gAudioNid;
  gAudioNid.hWnd = gWnd;
  gAudioNid.uID = 2;
  gAudioNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  gAudioNid.uCallbackMessage = WM_AUDIO_TRAY;
  gAudioNid.hIcon = gAudioIcon;
  wchar_t tip[128], battery[96];
  cmfBatteryText(&s, battery, 96);
  _snwprintf(tip, 128, L"%ls: %ls", s.name, battery);
  tip[127] = 0;
  wcscpy(gAudioNid.szTip, tip);
  if (gAudioShown) Shell_NotifyIconW(NIM_MODIFY, &gAudioNid);
  else gAudioShown = Shell_NotifyIconW(NIM_ADD, &gAudioNid) != 0;
}

static void padTrayUpdate(void);
static int gPadIconKey;

static void audioTrayRefreshIcon(void) {  // the taskbar's theme changed (the gamepad icon too)
  gAudioIconKey = -2;
  if (gAudioShown) audioTrayUpdate();
  gPadIconKey = -2;
  padTrayUpdate();
}

static void audioTrayRemove(void) {
  if (gAudioShown) Shell_NotifyIconW(NIM_DELETE, &gAudioNid);
  gAudioShown = false;
}

// ---- the gamepad icon: a third tray icon, shown while a wireless Xbox controller is
// connected, with its battery. The level comes from the controller's Bluetooth device
// (the percentage Windows shows in Settings > Bluetooth & devices), or else from XInput
// (only empty, low, medium or full). Checked when devices change and once a minute.

static NOTIFYICONDATAW gPadNid;
static bool gPadShown;
static HICON gPadIcon;
static int gPadIconKey = -2;  // (declared before audioTrayRefreshIcon)
static int gPadLevel = -1;        // %, -1 not known
static int gPadSteps = -1;        // XInput's 0-3 (empty, low, medium, full) when there's no percentage

// The battery percentage of a connected Bluetooth device whose name contains "Xbox".
static int padBluetoothBattery(wchar_t *name) {
  static const DEVPROPKEY battery = { { 0x104EA319, 0x6EE2, 0x4701, { 0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5 } }, 2 };
  HDEVINFO set = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
  if (set == INVALID_HANDLE_VALUE) return -1;
  SP_DEVINFO_DATA dev = { 0 };
  dev.cbSize = sizeof dev;
  int level = -1;
  for (DWORD i = 0; level < 0 && SetupDiEnumDeviceInfo(set, i, &dev); i++) {
    DEVPROPTYPE type;
    BYTE value = 0;
    if (!SetupDiGetDevicePropertyW(set, &dev, &battery, &type, &value, sizeof value, NULL, 0) || type != DEVPROP_TYPE_BYTE) continue;
    wchar_t friendly[64] = L"";
    if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_FRIENDLYNAME, NULL, (BYTE *)friendly, sizeof friendly, NULL))
      SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_DEVICEDESC, NULL, (BYTE *)friendly, sizeof friendly, NULL);
    wchar_t lower[64];
    wcscpy(lower, friendly);
    _wcslwr(lower);
    if (!wcsstr(lower, L"xbox")) continue;
    level = value <= 100 ? value : -1;
    wcscpy(name, friendly);
  }
  SetupDiDestroyDeviceInfoList(set);
  return level;
}

// Is a wireless XInput controller connected? steps gets its 0-3 battery level.
static bool padXInput(int *steps) {
  static HMODULE xinput;
  typedef struct { BYTE type, level; } BatteryInfo;  // XINPUT_BATTERY_INFORMATION
  typedef DWORD (WINAPI *XInputBatteryFn)(DWORD, BYTE, BatteryInfo *);
  static XInputBatteryFn battery;
  if (!xinput && (xinput = LoadLibraryW(L"xinput1_4.dll")) != NULL)
    battery = (XInputBatteryFn)(void *)GetProcAddress(xinput, "XInputGetBatteryInformation");
  for (DWORD i = 0; battery && i < 4; i++) {
    BatteryInfo b = { 0, 0 };
    if (battery(i, 0 /* the gamepad */, &b) != ERROR_SUCCESS) continue;
    if (b.type == 0 /* disconnected */ || b.type == 1 /* wired */) continue;
    *steps = b.level <= 3 ? b.level : -1;
    return true;
  }
  return false;
}

static void padTrayUpdate(void);

static void padCheck(void) {  // main thread: devices changed, or once a minute
  if (!gWnd) return;
  if (!gTrayPad) {  // the icon is turned off: nothing to check
    gPadName[0] = 0;
    gPadLevel = gPadSteps = -1;
    KillTimer(gWnd, TIMER_PAD_BATTERY);
    padTrayUpdate();
    return;
  }
  wchar_t name[64] = L"";
  int steps = -1;
  bool wireless = gGamepad && padXInput(&steps);
  int level = wireless ? padBluetoothBattery(name) : -1;
  if (!name[0]) wcscpy(name, L"Xbox controller");
  if (wireless != (gPadName[0] != 0) || level != gPadLevel || steps != gPadSteps)
    LOG("gamepad battery: %s%ls, %d%%, XInput level %d\n", wireless ? "" : "none", wireless ? name : L"", level, steps);
  gPadLevel = level;
  gPadSteps = steps;
  if (wireless) wcscpy(gPadName, name);
  else gPadName[0] = 0;
  // Once a minute while any gamepad is connected (a wireless one may only report itself a
  // little after it connects; see also padSoon).
  if (gGamepad) SetTimer(gWnd, TIMER_PAD_BATTERY, 60000, NULL);
  else KillTimer(gWnd, TIMER_PAD_BATTERY);
  padTrayUpdate();
}

// The level the icon shows: the percentage, or XInput's steps as 100/60/20/10.
static int padIconLevel(void) {
  if (!gPadName[0]) return -1;
  if (gPadLevel >= 0) return gPadLevel;
  static const int fromSteps[4] = { 10, 20, 60, 100 };
  return gPadSteps >= 0 ? fromSteps[gPadSteps] : -1;
}

static void padBatteryText(wchar_t *out, size_t n) {
  static const wchar_t *const steps[4] = { L"empty", L"low", L"medium", L"full" };
  if (gPadLevel >= 0) _snwprintf(out, n, L"Battery %d%%", gPadLevel);
  else if (gPadSteps >= 0) _snwprintf(out, n, L"Battery %ls", steps[gPadSteps]);
  else _snwprintf(out, n, L"Battery not known");
}

static void padTrayUpdate(void) {
  if (!gWnd) return;
  if (!gPadName[0]) {
    if (gPadShown) Shell_NotifyIconW(NIM_DELETE, &gPadNid);
    gPadShown = false;
    return;
  }
  int level = padIconLevel(), key = level + (lightTaskbar() ? 1000 : 0);
  if (!gPadIcon || key != gPadIconKey) {
    HICON old = gPadIcon;
    gPadIcon = makeDeviceIcon(6, level);
    gPadIconKey = key;
    if (old) DestroyIcon(old);
  }
  gPadNid.cbSize = sizeof gPadNid;
  gPadNid.hWnd = gWnd;
  gPadNid.uID = 3;
  gPadNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  gPadNid.uCallbackMessage = WM_PAD_TRAY;
  gPadNid.hIcon = gPadIcon;
  wchar_t battery[48];
  padBatteryText(battery, 48);
  _snwprintf(gPadNid.szTip, 128, L"%ls: %ls", gPadName, battery);
  if (gPadShown) Shell_NotifyIconW(NIM_MODIFY, &gPadNid);
  else gPadShown = Shell_NotifyIconW(NIM_ADD, &gPadNid) != 0;
}

static void padTrayRemove(void) {
  if (gPadShown) Shell_NotifyIconW(NIM_DELETE, &gPadNid);
  gPadShown = false;
}

static void showPadMenu(void) {
  if (!gPadName[0]) return;
  POINT p;
  GetCursorPos(&p);
  HMENU menu = CreatePopupMenu();
  wchar_t battery[48];
  padBatteryText(battery, 48);
  addHeader(menu, gPadName);
  addInfo(menu, battery);
  SetForegroundWindow(gWnd);
  TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, p.x, p.y, 0, gWnd, NULL);
  PostMessageW(gWnd, WM_NULL, 0, 0);
  DestroyMenu(menu);
}

// The buds reported something (WM_CMF_CHANGED): tooltip and icon, low lag.
static void cmfChanged(void) {
  audioTrayUpdate();
  cmfGameUpdate();
}

// A frame from the buds (buds thread).
static void cmfFrame(USHORT command, const BYTE *p, int len) {
  bool changed = true;
  AcquireSRWLockExclusive(&gCmfLock);
  switch (command) {
    case 0x4007: case 0xE001:  // battery: count, then (id, level | 0x80 when charging)
      if (len >= 1) gCmf.box = -1;  // the case is only in the report while it's available
      for (int i = 0; len >= 1 && i < p[0] && 2 + i * 2 < len; i++) {
        BYTE id = p[1 + i * 2], v = p[2 + i * 2];
        int level = v & 0x7F;
        bool charging = (v & 0x80) != 0;
        if (id == 2) { gCmf.left = level; gCmf.leftCharging = charging; }
        if (id == 3) { gCmf.right = level; gCmf.rightCharging = charging; }
        if (id == 4) { gCmf.box = level; gCmf.boxCharging = charging; }
        if (id != 2 && id != 3 && id != 4) { gCmf.single = level; gCmf.singleCharging = charging; }  // headphones
      }
      break;
    case 0x401E: case 0xE003:  // noise control: 01, mode
      if (len >= 2) gCmf.anc = p[1] == 0x07 ? CMF_ANC_TRANSPARENCY : p[1] == 0x05 ? CMF_ANC_OFF : p[1] >= 1 && p[1] <= 4 ? CMF_ANC_ON : -1;
      break;
    case 0x4041:  // low lag mode: 1 on, 2 off
      if (len >= 1) gCmf.lag = p[0] == 1;
      break;
    default:
      changed = false;
  }
  ReleaseSRWLockExclusive(&gCmfLock);
  LOG("CMF Buds: reply %04x, %d bytes%s\n", command, len, changed ? "" : " (not used)");
  if (changed && gWnd) PostMessageW(gWnd, WM_CMF_CHANGED, 0, 0);
}

// ---- WinRT StreamSocket, by vtable slot

typedef HRESULT (WINAPI *RoActivateInstanceFn)(HSTRING, void **);
static RoActivateInstanceFn pCmfActivate;
static RoGetActivationFactoryFn pCmfFactory;
static WindowsCreateStringFn pCmfCreateString;
static WindowsDeleteStringFn pCmfDeleteString;

static const GUID IID_CmfInspectable = { 0xaf86e2e0, 0xb12d, 0x4c6a, { 0x9c, 0x5a, 0xd7, 0xaa, 0x65, 0x10, 0x1e, 0x90 } };
static const GUID IID_CmfStreamSocket = { 0x69a22cf3, 0xfc7b, 0x4857, { 0xaf, 0x38, 0xf6, 0xe7, 0xde, 0x6a, 0x5b, 0x49 } };
static const GUID IID_CmfHostNameFactory = { 0x458c23ed, 0x712f, 0x4576, { 0xad, 0xf1, 0xc2, 0x0b, 0x2c, 0x64, 0x35, 0x58 } };
static const GUID IID_CmfClosable = { 0x30d5a829, 0x7fa4, 0x4026, { 0x83, 0xbb, 0xd7, 0x5b, 0xae, 0x4e, 0xa9, 0x9e } };
static const GUID IID_CmfBuffer = { 0x905a0fe0, 0xbc53, 0x11df, { 0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda } };
static const GUID IID_CmfBufferByteAccess = { 0x905a0fef, 0xbc53, 0x11df, { 0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda } };

// An IBuffer of our own around a byte array (the WinRT streams read into and write from
// it), with IBufferByteAccess for the raw bytes. Static: never freed.
typedef struct CmfBuffer CmfBuffer;
typedef struct { void **vtbl; CmfBuffer *parent; } CmfByteAccess;
struct CmfBuffer {
  void **vtbl;
  CmfByteAccess access;
  BYTE data[1024];
  UINT32 length;
};

static HRESULT STDMETHODCALLTYPE cbQI(CmfBuffer *b, REFIID iid, void **out) {
  if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_CmfInspectable) || IsEqualGUID(iid, &IID_CmfBuffer)) { *out = b; return S_OK; }
  if (IsEqualGUID(iid, &IID_CmfBufferByteAccess)) { *out = &b->access; return S_OK; }
  *out = NULL;
  return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE cbAddRef(CmfBuffer *b) { (void)b; return 2; }
static ULONG STDMETHODCALLTYPE cbRelease(CmfBuffer *b) { (void)b; return 1; }
static HRESULT STDMETHODCALLTYPE cbGetIids(CmfBuffer *b, ULONG *n, GUID **iids) { (void)b; *n = 0; *iids = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE cbGetClassName(CmfBuffer *b, HSTRING *name) { (void)b; *name = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE cbGetTrust(CmfBuffer *b, int *trust) { (void)b; *trust = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE cbCapacity(CmfBuffer *b, UINT32 *v) { (void)b; *v = sizeof b->data; return S_OK; }
static HRESULT STDMETHODCALLTYPE cbGetLength(CmfBuffer *b, UINT32 *v) { *v = b->length; return S_OK; }
static HRESULT STDMETHODCALLTYPE cbPutLength(CmfBuffer *b, UINT32 v) {
  if (v > sizeof b->data) return E_INVALIDARG;
  b->length = v;
  return S_OK;
}
static HRESULT STDMETHODCALLTYPE cbaQI(CmfByteAccess *a, REFIID iid, void **out) { return cbQI(a->parent, iid, out); }
static ULONG STDMETHODCALLTYPE cbaAddRef(CmfByteAccess *a) { (void)a; return 2; }
static ULONG STDMETHODCALLTYPE cbaRelease(CmfByteAccess *a) { (void)a; return 1; }
static HRESULT STDMETHODCALLTYPE cbaBuffer(CmfByteAccess *a, BYTE **out) { *out = a->parent->data; return S_OK; }
static void *gCbVtbl[9] = { (void *)cbQI, (void *)cbAddRef, (void *)cbRelease, (void *)cbGetIids, (void *)cbGetClassName,
                            (void *)cbGetTrust, (void *)cbCapacity, (void *)cbGetLength, (void *)cbPutLength };
static void *gCbaVtbl[4] = { (void *)cbaQI, (void *)cbaAddRef, (void *)cbaRelease, (void *)cbaBuffer };
static CmfBuffer gCmfReadBuf = { gCbVtbl, { gCbaVtbl, &gCmfReadBuf }, { 0 }, 0 };
static CmfBuffer gCmfWriteBuf = { gCbVtbl, { gCbaVtbl, &gCmfWriteBuf }, { 0 }, 0 };

typedef HRESULT (STDMETHODCALLTYPE *QIFn)(void *self, REFIID iid, void **out);

// An async operation's status: 0 running, 1 completed, 2 canceled, 3 error.
static int cmfAsyncStatus(void *op, HRESULT *error) {
  void *info = NULL;
  INT32 status = 3;
  if (SUCCEEDED(((QIFn)VT(op, 0))(op, &IID_AsyncInfo, &info))) {
    ((GetI32Fn)VT(info, 7))(info, &status);
    if (status == 3 && error) ((GetI32Fn)VT(info, 8))(info, (INT32 *)error);
    RELEASE(info);
  }
  return status;
}

static void cmfAsyncCancel(void *op) {
  void *info = NULL;
  if (SUCCEEDED(((QIFn)VT(op, 0))(op, &IID_AsyncInfo, &info))) {
    ((HRESULT (STDMETHODCALLTYPE *)(void *))VT(info, 9))(info);  // Cancel
    RELEASE(info);
  }
}

// Waits for an async operation: true if it completed.
static bool cmfAsyncWait(void *op, int ms) {
  HRESULT error = 0;
  int status = 0;
  for (int t = 0; (status = cmfAsyncStatus(op, &error)) == 0 && t < ms; t += 20) Sleep(20);
  if (status == 0) cmfAsyncCancel(op);
  if (status == 3) LOG("CMF Buds: error 0x%08lx\n", (unsigned long)error);
  return status == 1;
}

static bool cmfWinrtLoad(void) {
  static int loaded;  // 1 yes, -1 no
  if (loaded) return loaded > 0;
  HMODULE combase = LoadLibraryW(L"combase.dll");
  RoInitializeFn init = combase ? (RoInitializeFn)(void *)GetProcAddress(combase, "RoInitialize") : NULL;
  if (combase) {
    pCmfActivate = (RoActivateInstanceFn)(void *)GetProcAddress(combase, "RoActivateInstance");
    pCmfFactory = (RoGetActivationFactoryFn)(void *)GetProcAddress(combase, "RoGetActivationFactory");
    pCmfCreateString = (WindowsCreateStringFn)(void *)GetProcAddress(combase, "WindowsCreateString");
    pCmfDeleteString = (WindowsDeleteStringFn)(void *)GetProcAddress(combase, "WindowsDeleteString");
  }
  loaded = init && pCmfActivate && pCmfFactory && pCmfCreateString && pCmfDeleteString && SUCCEEDED(init(1)) ? 1 : -1;  // 1: multithreaded
  if (loaded < 0) LOG("CMF Buds: Windows Runtime not available\n");
  return loaded > 0;
}

static HSTRING cmfString(const wchar_t *s) {
  HSTRING h = NULL;
  pCmfCreateString(s, (UINT32)wcslen(s), &h);
  return h;
}

typedef struct { void *socket, *input, *output; } CmfConn;

static void cmfClose(CmfConn *c) {
  if (c->input) RELEASE(c->input);
  if (c->output) RELEASE(c->output);
  if (c->socket) {
    void *closable = NULL;
    if (SUCCEEDED(((QIFn)VT(c->socket, 0))(c->socket, &IID_CmfClosable, &closable))) {
      ((HRESULT (STDMETHODCALLTYPE *)(void *))VT(closable, 6))(closable);  // Close
      RELEASE(closable);
    }
    RELEASE(c->socket);
  }
  memset(c, 0, sizeof *c);
}

static bool cmfConnect(BLUETOOTH_ADDRESS remote, CmfConn *c) {
  memset(c, 0, sizeof *c);
  BLUETOOTH_FIND_RADIO_PARAMS rp = { 0 };
  rp.dwSize = sizeof rp;
  HANDLE radio = NULL;
  HBLUETOOTH_RADIO_FIND rf = BluetoothFindFirstRadio(&rp, &radio);
  if (!rf) return false;
  BluetoothFindRadioClose(rf);
  BLUETOOTH_RADIO_INFO ri = { 0 };
  ri.dwSize = sizeof ri;
  DWORD got = BluetoothGetRadioInfo(radio, &ri);
  CloseHandle(radio);
  if (got != ERROR_SUCCESS) return false;
  wchar_t local[20], remoteText[20], service[160];
  const BYTE *l = ri.address.rgBytes, *r = remote.rgBytes;
  _snwprintf(local, 20, L"%02x:%02x:%02x:%02x:%02x:%02x", l[5], l[4], l[3], l[2], l[1], l[0]);
  _snwprintf(remoteText, 20, L"%02x:%02x:%02x:%02x:%02x:%02x", r[5], r[4], r[3], r[2], r[1], r[0]);
  _snwprintf(service, 160, L"Bluetooth#Bluetooth%ls-%ls#RFCOMM:00000000:{aeac4a03-dff5-498f-843a-34487cf133eb}", local, remoteText);

  bool ok = false;
  void *factory = NULL, *host = NULL, *inspectable = NULL, *action = NULL;
  HSTRING hostClass = cmfString(L"Windows.Networking.HostName"), hostText = cmfString(remoteText);
  HSTRING socketClass = cmfString(L"Windows.Networking.Sockets.StreamSocket"), serviceText = cmfString(service);
  if (SUCCEEDED(pCmfFactory(hostClass, &IID_CmfHostNameFactory, &factory)) &&
      SUCCEEDED(((HRESULT (STDMETHODCALLTYPE *)(void *, HSTRING, void **))VT(factory, 6))(factory, hostText, &host)) &&  // CreateHostName
      SUCCEEDED(pCmfActivate(socketClass, &inspectable)) &&
      SUCCEEDED(((QIFn)VT(inspectable, 0))(inspectable, &IID_CmfStreamSocket, &c->socket)) &&
      SUCCEEDED(((HRESULT (STDMETHODCALLTYPE *)(void *, void *, HSTRING, void **))VT(c->socket, 11))(c->socket, host, serviceText, &action)) &&  // ConnectAsync
      cmfAsyncWait(action, 10000) &&
      SUCCEEDED(((GetPtrFn)VT(c->socket, 8))(c->socket, &c->input)) &&    // InputStream
      SUCCEEDED(((GetPtrFn)VT(c->socket, 9))(c->socket, &c->output)))     // OutputStream
    ok = true;
  if (action) RELEASE(action);
  if (inspectable) RELEASE(inspectable);
  if (host) RELEASE(host);
  if (factory) RELEASE(factory);
  pCmfDeleteString(hostClass);
  pCmfDeleteString(hostText);
  pCmfDeleteString(socketClass);
  pCmfDeleteString(serviceText);
  if (!ok) cmfClose(c);
  return ok;
}

static void *cmfStartRead(CmfConn *c) {
  void *op = NULL;
  gCmfReadBuf.length = 0;
  if (FAILED(((HRESULT (STDMETHODCALLTYPE *)(void *, void *, UINT32, UINT32, void **))VT(c->input, 6))(
          c->input, &gCmfReadBuf, sizeof gCmfReadBuf.data, 1 /* partial */, &op)))  // ReadAsync
    return NULL;
  return op;
}

static bool cmfWrite(CmfConn *c, const BYTE *data, int n) {
  memcpy(gCmfWriteBuf.data, data, n);
  gCmfWriteBuf.length = (UINT32)n;
  void *op = NULL;
  if (FAILED(((HRESULT (STDMETHODCALLTYPE *)(void *, void *, void **))VT(c->output, 6))(c->output, &gCmfWriteBuf, &op)))  // WriteAsync
    return false;
  bool ok = cmfAsyncWait(op, 3000);
  RELEASE(op);
  return ok;
}

// The connected CMF earbuds, if any: their Bluetooth address and name.
static bool cmfFind(BLUETOOTH_ADDRESS *address, wchar_t *name) {
  BLUETOOTH_DEVICE_SEARCH_PARAMS sp = { 0 };
  sp.dwSize = sizeof sp;
  sp.fReturnAuthenticated = sp.fReturnRemembered = sp.fReturnConnected = TRUE;
  BLUETOOTH_DEVICE_INFO di = { 0 };
  di.dwSize = sizeof di;
  HBLUETOOTH_DEVICE_FIND f = BluetoothFindFirstDevice(&sp, &di);
  bool found = false;
  if (!f) return false;
  do {
    if (di.fConnected && (!_wcsnicmp(di.szName, L"CMF ", 4) || !_wcsnicmp(di.szName, L"Nothing ", 8) ||
                          !_wcsnicmp(di.szName, L"Ear (", 5))) {
      *address = di.Address;
      _snwprintf(name, 64, L"%ls", di.szName);
      found = true;
    }
    di.dwSize = sizeof di;
  } while (!found && BluetoothFindNextDevice(f, &di));
  BluetoothFindDeviceClose(f);
  return found;
}

// Splits the received bytes into frames.
static void cmfReceive(const BYTE *data, int n) {
  static BYTE buf[4096];
  static int have;
  if (gDebugOn) {
    char hex[3 * 48 + 1] = "";
    for (int i = 0; i < n && i < 48; i++) snprintf(hex + i * 3, 4, "%02x ", data[i]);
    LOG("CMF Buds: received %d bytes: %s%s\n", n, hex, n > 48 ? "..." : "");
  }
  if (have + n > (int)sizeof buf) have = 0;
  memcpy(buf + have, data, n);
  have += n;
  int at = 0;
  while (have - at >= 10) {
    // 55 60 01: a reply to a request; 55 20 00: something the buds send by themselves
    if (buf[at] != 0x55 || (buf[at + 1] != 0x60 && buf[at + 1] != 0x20)) { at++; continue; }
    int len = buf[at + 5] | buf[at + 6] << 8, total = 8 + len + 2;
    if (len > 1024) { at++; continue; }
    if (have - at < total) break;
    // (The buds' own frames end in two bytes that aren't a CRC of the frame, sometimes ff ff:
    // not checked. Frames sent to them do need the CRC.)
    cmfFrame((USHORT)(buf[at + 3] | buf[at + 4] << 8), buf + at + 8, len);
    at += total;
  }
  memmove(buf, buf + at, have - at);
  have -= at;
}

static void cmfSetConnected(bool connected, const wchar_t *name) {
  AcquireSRWLockExclusive(&gCmfLock);
  memset(&gCmf, 0, sizeof gCmf);
  gCmf.left = gCmf.right = gCmf.box = gCmf.single = gCmf.anc = gCmf.lag = -1;
  gCmf.connected = connected;
  if (name) _snwprintf(gCmf.name, 64, L"%ls", name);
  gCmfQueueCount = 0;
  ReleaseSRWLockExclusive(&gCmfLock);
  if (gWnd) PostMessageW(gWnd, WM_CMF_CHANGED, 0, 0);
}

static DWORD WINAPI cmfThread(void *arg) {
  (void)arg;
  if (!cmfWinrtLoad()) return 0;
  cmfSetConnected(false, NULL);
  for (;;) {
    WaitForSingleObject(gCmfWake, 60000);  // devices changed, or once a minute
    BLUETOOTH_ADDRESS address;
    wchar_t name[64];
    if (!cmfFind(&address, name)) continue;
    CmfConn c;
    if (!cmfConnect(address, &c)) {
      LOG("CMF Buds: %ls connected, but its control channel didn't open\n", name);
      continue;
    }
    LOG("CMF Buds: connected to %ls\n", name);
    cmfSetConnected(true, name);
    cmfQueryAll();
    void *read = cmfStartRead(&c);
    DWORD lastBattery = GetTickCount();
    while (read) {
      WaitForSingleObject(gCmfWake, 100);
      for (;;) {  // send what's queued
        BYTE f[32];
        int n = 0;
        AcquireSRWLockExclusive(&gCmfLock);
        if (gCmfQueueCount) {
          n = gCmfQueueLen[0];
          memcpy(f, gCmfQueue[0], n);
          gCmfQueueCount--;
          memmove(gCmfQueue, gCmfQueue + 1, sizeof gCmfQueue[0] * gCmfQueueCount);
          memmove(gCmfQueueLen, gCmfQueueLen + 1, sizeof gCmfQueueLen[0] * gCmfQueueCount);
        }
        ReleaseSRWLockExclusive(&gCmfLock);
        if (!n) break;
        if (!cmfWrite(&c, f, n)) { LOG("CMF Buds: couldn't send\n"); break; }
      }
      HRESULT error = 0;
      int status = cmfAsyncStatus(read, &error);
      if (status == 1) {
        // The bytes come in the buffer the operation returns, which needn't be ours.
        void *result = NULL, *access = NULL;
        UINT32 n = 0;
        BYTE *bytes = NULL;
        if (SUCCEEDED(((GetPtrFn)VT(read, 10))(read, &result)) && result) {  // GetResults
          ((GetU32Fn)VT(result, 7))(result, &n);                              // IBuffer.Length
          if (n && SUCCEEDED(((QIFn)VT(result, 0))(result, &IID_CmfBufferByteAccess, &access))) {
            ((HRESULT (STDMETHODCALLTYPE *)(void *, BYTE **))VT(access, 3))(access, &bytes);  // Buffer
            if (bytes) cmfReceive(bytes, (int)n);
            RELEASE(access);
          } else if (n) {
            LOG("CMF Buds: %u bytes received, but couldn't read them\n", n);
          }
          RELEASE(result);
        }
        bool closed = n == 0;  // the other end closed it
        RELEASE(read);
        read = closed ? NULL : cmfStartRead(&c);
      } else if (status != 0) {
        RELEASE(read);
        read = NULL;
      }
      if (GetTickCount() - lastBattery > 60000) { lastBattery = GetTickCount(); cmfQuery(0xC007); }
      DWORD requery = gCmfRequeryAt;
      if (requery && (LONG)(GetTickCount() - requery) >= 0) {  // after a change from here: ask again
        gCmfRequeryAt = 0;
        cmfQuery(0xC01E);
        cmfQuery(0xC041);
      }
    }
    cmfClose(&c);
    LOG("CMF Buds: disconnected\n");
    cmfSetConnected(false, NULL);
  }
  return 0;
}

static void cmfUpdate(void) {  // at startup
  if (gCmfWake) return;
  gCmfWake = CreateEventW(NULL, FALSE, TRUE, NULL);  // signaled: look right away
  HANDLE t = CreateThread(NULL, 0, cmfThread, NULL, 0, NULL);
  if (t) CloseHandle(t);
}

static void cmfDevicesChanged(void) { if (gCmfWake) SetEvent(gCmfWake); }

// The earphones icon's menu (main thread): the device's name, its battery and its controls.
static void showAudioMenu(void) {
  CmfState s = cmfState();
  if (!s.connected) return;
  POINT p;
  GetCursorPos(&p);
  HMENU menu = CreatePopupMenu();
  wchar_t battery[96];
  cmfBatteryText(&s, battery, 96);
  addHeader(menu, s.name);
  addInfo(menu, battery);
  // Only what the device has reported (so supports).
  if (s.anc >= 0) addToggle(menu, ID_CMF_ANC, s.anc == CMF_ANC_ON, L"Noise cancellation");  // off: noise control off
  if (s.lag >= 0) addToggle(menu, ID_CMF_LAG, s.lag == 1, L"Low lag mode");
  SetForegroundWindow(gWnd);
  int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, gWnd, NULL);  // (notifies: tooltips)
  menuTipHide();
  PostMessageW(gWnd, WM_NULL, 0, 0);
  DestroyMenu(menu);
  s = cmfState();
  if (s.connected && cmd == ID_CMF_ANC) cmfSetAnc(s.anc == CMF_ANC_ON ? CMF_ANC_OFF : CMF_ANC_ON);  // (transparency: on)
  if (s.connected && cmd == ID_CMF_LAG) cmfToggleLag();
}
// ---------------------------------------------------------------- window plumbing

static LRESULT CALLBACK wndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_INPUT:
      onRawInput((HRAWINPUT)lp);
      break;  // DefWindowProc must still see WM_INPUT
    case WM_MENUSELECT: menuTipSelect(wp, lp); return 0;
    case WM_TIMER:
      if (wp == TIMER_RELEASE) { endDrag(); return 0; }
      if (wp == TIMER_SETTINGS) { KillTimer(w, TIMER_SETTINGS); settingsLoad(true); updateSignal(false); return 0; }
      if (wp == TIMER_STEAM_ECO) { steamEcoTimer(); return 0; }
      if (wp == TIMER_GHELPER_UP) { gHelperCatchUp(); return 0; }
      if (wp == TIMER_APPBAR) { KillTimer(w, TIMER_APPBAR); videoUpdate(); return 0; }
      if (wp == TIMER_GAMEPADS) { KillTimer(w, TIMER_GAMEPADS); gamepadsChanged(); return 0; }
      if (wp == TIMER_GAME_FRONT) { gamepadBacklightEvaluate(); return 0; }
      if (wp == TIMER_MENU_TIP) { menuTipShow(); return 0; }
      if (wp == TIMER_STEAM_WIN) { swCheck(); return 0; }
      if (wp == TIMER_WIFI) { wifiCheck(); wifiLostCheck(); return 0; }
      if (wp == TIMER_TP_CHECK) { tpCheck(); return 0; }
      if (wp == TIMER_TP_VERIFY) { tpVerify(); return 0; }
      if (wp == TIMER_PAD_BATTERY) { padCheck(); return 0; }
      if (wp == TIMER_PAD_SOON) {
        padCheck();
        if (--gPadSoon <= 0 || gPadName[0]) KillTimer(w, TIMER_PAD_SOON);
        return 0;
      }
      if (wp == TIMER_BACKLIGHT) { KillTimer(w, TIMER_BACKLIGHT); if (gBacklightOff) backlightSet(0); return 0; }
      if (wp == TIMER_STEAM_WINDOWS) { KillTimer(w, TIMER_STEAM_WINDOWS); steamRecheck(); return 0; }
      if (wp == TIMER_UPDATE_CHECK) { KillTimer(w, TIMER_UPDATE_CHECK); if (gCheckUpdates) updateCheck(true); return 0; }
      if (wp == TIMER_TRAY_RETRY) { trayAdd(); return 0; }
      if (wp == TIMER_SAVE) {
        checkSettings();
        if (gSettingsWatch == INVALID_HANDLE_VALUE) settingsLoad(true);
        if (gCurveDirty) curveSave();
        return 0;
      }
      break;
    case WM_UPDATE_RESULT:
      updateResult((UpdateResult *)lp);
      return 0;
    case WM_POWERBROADCAST:
      if (wp == PBT_APMPOWERSTATUSCHANGE) steamPowerChanged();
      // G-Helper sets the backlight again after these: turn it off again after it.
      if ((wp == PBT_APMPOWERSTATUSCHANGE || wp == PBT_APMRESUMEAUTOMATIC) && gBacklightOff)
        SetTimer(w, TIMER_BACKLIGHT, 2000, NULL);
      if (wp == PBT_APMRESUMEAUTOMATIC) wifiStart();  // give WiFi time to come back by itself
      if (wp == PBT_APMRESUMEAUTOMATIC) swScreenChanged("woke up");
      if (wp == PBT_POWERSETTINGCHANGE && lp) {  // the screen on or off (the lid)
        POWERBROADCAST_SETTING *ps = (POWERBROADCAST_SETTING *)lp;
        if (IsEqualGUID(&ps->PowerSetting, &kConsoleDisplayState) && ps->DataLength >= sizeof(DWORD) &&
            *(DWORD *)ps->Data == 1)
          swScreenChanged("the screen came on");
      }
      return TRUE;
    case WM_DEVICECHANGE:
      if (wp == DBT_DEVNODES_CHANGED) { SetTimer(w, TIMER_GAMEPADS, 1000, NULL); cmfDevicesChanged(); wifiCheck(); }
      return TRUE;
    case WM_CMF_CHANGED:
      cmfChanged();
      return 0;
    case WM_APPBAR_NOTIFY:
      if (wp == ABN_FULLSCREENAPP) videoEvaluate();
      return 0;
    case WM_VIDEO_PLAYING:
      videoPlayingChanged(wp != 0, (HWND)lp);
      return 0;
    case WM_WATCH_UPDATE:
      windowWatchUpdate();
      return 0;
    case WM_DEBUG_ESCAPE:
      if (gDebugOn) debugFinish();
      return 0;
    case WM_CANCEL_DRAG:
      if (gReleasePending) { LOG("cursor moved during grace period\n"); endDrag(); }
      return 0;
    case WM_PAD_TRAY:
      if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) showPadMenu();
      return 0;
    case WM_AUDIO_TRAY:
      if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) showAudioMenu();
      return 0;
    case WM_TRAY:
      if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) showTrayMenu();
      if (lp == NIN_BALLOONUSERCLICK && gPendingTag[0]) updateInstallPending();  // "an update is available" clicked
      else if (lp == NIN_BALLOONUSERCLICK && gTpClickOpens) {  // the touchpad instructions clicked
        gTpClickOpens = false;
        launchAsUser(L"ms-settings:devices-touchpad");
      }
      return 0;
    case WM_TP_ANSWER:
      tpAnswer((int)wp);
      return 0;
    case WM_DISPLAYCHANGE:
      swScreenChanged("the screen changed");
      break;
    case WM_SETTINGCHANGE:
      if (wp == SPI_SETWORKAREA) swScreenChanged("the work area changed");
      if (lp && wcscmp((LPCWSTR)lp, L"ImmersiveColorSet") == 0) { trayRefreshIcon(); audioTrayRefreshIcon(); }
      checkSettings();
      break;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    default:
      if (msg == gTaskbarCreated && gTaskbarCreated) {  // Explorer restarted
        trayAdd();
        gAudioShown = false;  // added again, if it applies
        audioTrayUpdate();
        gPadShown = false;
        padTrayUpdate();
        gAppBar = false;  // its app bars are gone too
        videoUpdate();
        return 0;
      }
      if (msg == gQuitMsg && gQuitMsg) {  // a newer copy is being installed
        quit();
        return 0;
      }
  }
  return DefWindowProcW(w, msg, wp, lp);
}


static int run(void) {
  InitializeCriticalSection(&gLogLock);
  int argc = 0;
  LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argv && argc >= 2 && wcscmp(argv[1], L"--install") == 0)
    return installTask(argc >= 3 ? argv[2] : NULL, argc >= 4 ? wcstoul(argv[3], NULL, 10) : 0);
  if (argv && argc >= 2 && wcscmp(argv[1], L"--configure") == 0) return configureTask(argc >= 3 ? argv[2] : NULL);
  if (argv && argc >= 2 && wcscmp(argv[1], L"--uninstall") == 0) return uninstallInteractive();
  if (argv && argc >= 2 && wcscmp(argv[1], L"--uninstall-now") == 0) {
    return uninstallNow(argc >= 3 ? wcstoul(argv[2], NULL, 10) : 0);
  }
  if (argv && argc >= 2 && wcscmp(argv[1], L"--update") == 0)
    return applyUpdate(argc >= 3 ? wcstoul(argv[2], NULL, 10) : 0);

  gQuitMsg = RegisterWindowMessageW(L"Win-HelperQuit");
  settingsLoad(false);
  gRunAsAdmin = !installDeclined();  // with admin rights, unless that prompt was declined

  // Started from anywhere but Program Files (a download, a fresh build): install or update.
  if (!isElevated() && !isInstalledCopy() && !installDeclined()) {
    int result = installViaUac();
    if (result == 0) {
      markJustInstalled(true);
      if (launchInstalled()) return 0;
      markJustInstalled(false);
    } else if (result == -1) {  // UAC declined: run from here, without admin rights, and don't ask again
      setInstallDeclined(true);
      gRunAsAdmin = false;
    } else {
      MessageBoxW(NULL, L"Win-Helper couldn't be installed in Program Files.\n\n"
                        L"If it is running, quit it from its tray icon, then run this again.",
                  L"Win-Helper", MB_OK | MB_ICONWARNING);
      return 0;
    }
  }

  HANDLE mutex = CreateMutexW(NULL, TRUE, L"Local\\Win-Helper");
  gMutex = mutex;
  DWORD err = GetLastError();
  // ACCESS_DENIED: an elevated instance already holds it.
  if ((mutex && err == ERROR_ALREADY_EXISTS) || (!mutex && err == ERROR_ACCESS_DENIED)) {
    return 0;
  }

  // Started without admin rights (e.g. from the Start menu) while it should have them:
  // the task starts the admin instance, without a prompt.
  if (!isElevated() && gRunAsAdmin && isInstalledCopy() && taskExists()) {
    if (gMutex) { CloseHandle(gMutex); gMutex = NULL; }
    if (startTask()) return 0;
    // couldn't start the task: carry on, applyStartup below sorts it out
  }
  ensureStartMenuShortcut();

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
  QueryPerformanceFrequency(&gFreq);
  QueryPerformanceCounter(&gLastFrame);
  gTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

  HINSTANCE inst = GetModuleHandleW(NULL);
  WNDCLASSW wc = { 0 };
  wc.lpfnWndProc = wndProc;
  wc.hInstance = inst;
  wc.lpszClassName = L"Win-HelperWindow";
  if (!RegisterClassW(&wc)) return 1;
  // Hidden top-level window (never shown): receives touchpad input, tray and Explorer messages.
  gWnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Win-Helper", WS_POPUP,
                         0, 0, 0, 0, NULL, NULL, inst, NULL);
  if (!gWnd) return 1;

  // When running elevated, let the (non-elevated) taskbar reach us.
  ChangeWindowMessageFilterEx(gWnd, WM_TRAY, MSGFLT_ALLOW, NULL);
  ChangeWindowMessageFilterEx(gWnd, WM_AUDIO_TRAY, MSGFLT_ALLOW, NULL);
  ChangeWindowMessageFilterEx(gWnd, WM_PAD_TRAY, MSGFLT_ALLOW, NULL);
  ChangeWindowMessageFilterEx(gWnd, WM_APPBAR_NOTIFY, MSGFLT_ALLOW, NULL);  // from Explorer, which isn't elevated
  ChangeWindowMessageFilterEx(gWnd, gTaskbarCreated, MSGFLT_ALLOW, NULL);
  ChangeWindowMessageFilterEx(gWnd, WM_COMMAND, MSGFLT_ALLOW, NULL);
  ChangeWindowMessageFilterEx(gWnd, gQuitMsg, MSGFLT_ALLOW, NULL);

  RAWINPUTDEVICE rid = { PAGE_DIGITIZER, USAGE_TOUCHPAD, RIDEV_INPUTSINK, gWnd };
  if (!RegisterRawInputDevices(&rid, 1, sizeof rid)) {
    LOG("RegisterRawInputDevices failed: %lu\n", GetLastError());
    return 1;
  }
  LOG("listening for touchpad input\n");

  DWORD remapThreadId = 0;
  HANDLE remap = CreateThread(NULL, 0, remapThread, NULL, 0, &remapThreadId);

  curveLoad();
  settingsLoad(false);
  iconsUpdate();
  steamUpdate();
  videoUpdate();
  gamepadUpdate();
  plexUpdate();
  mpvUpdate();
  cmfUpdate();
  titleBarsUpdate();  // the first settingsLoad ran before there was a window, and this one
                      // skips the unchanged file: title bars wouldn't be colored until an edit
  settingsWatchStart();
  SetTimer(gWnd, TIMER_SAVE, SAVE_INTERVAL_MS, NULL);
  gIcon = makeIcon();
  trayAdd();
  if (gThreeFingerDrag) tpCheckSoon();  // Windows' touchpad settings (see tpCheck)
  wifiStart();
  swStart();  // Steam's oversized window
  RegisterPowerSettingNotification(gWnd, &kConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);  // (the lid: swScreenChanged)
  cleanUpdateDownloads();
  if (gSettingsError[0]) { trayNotify(L"Win-Helper settings", gSettingsError); gSettingsError[0] = 0; }
  applyStartup();
  updateSignal(true);
  if (gCheckUpdates) SetTimer(gWnd, TIMER_UPDATE_CHECK, UPDATE_CHECK_DELAY_MS, NULL);
  if (takeFlag(L"just-updated")) {
    wchar_t msg[96];
    _snwprintf(msg, 96, L"You're now running Win-Helper %hs.", APP_VERSION_STR);
    trayNotify(L"Win-Helper updated", msg);
  }
  if (takeFlag(L"update-failed"))
    trayNotify(L"Win-Helper update failed", L"The new version couldn't be installed in Program Files, so the previous one is still running.");
  if (justInstalled()) {
    markJustInstalled(false);
    trayNotify(L"Win-Helper is installed and running",
               L"It starts with Windows from now on. Its menu is behind this icon in the system tray.");
  }

  MSG m;
  for (bool running = true; running;) {
    HANDLE watch[5];
    DWORD handles = 0;
    int settingsAt = -1, steamAt = -1, gHelperAt = -1;
    if (gSettingsWatch != INVALID_HANDLE_VALUE) { settingsAt = handles; watch[handles++] = gSettingsWatch; }
    if (gSteamKeyEvent) { steamAt = handles; watch[handles++] = gSteamKeyEvent; }
    if (gGHelperProcess) { gHelperAt = handles; watch[handles++] = gGHelperProcess; }
    int localAt = -1;
    if (gLocalAppDataWatch != INVALID_HANDLE_VALUE) { localAt = handles; watch[handles++] = gLocalAppDataWatch; }
    DWORD r = MsgWaitForMultipleObjects(handles, watch, FALSE, INFINITE, QS_ALLINPUT);
    if (settingsAt >= 0 && r == WAIT_OBJECT_0 + (DWORD)settingsAt) {  // something in %APPDATA%\Win-Helper changed:
      SetTimer(gWnd, TIMER_SETTINGS, 150, NULL);  // look once the editor has finished writing
      FindNextChangeNotification(gSettingsWatch);
      continue;
    }
    if (localAt >= 0 && r == WAIT_OBJECT_0 + (DWORD)localAt) {  // a new folder in %LOCALAPPDATA%: Plex installed?
      FindNextChangeNotification(gLocalAppDataWatch);
      mpvUpdate();
      continue;
    }
    if (gHelperAt >= 0 && r == WAIT_OBJECT_0 + (DWORD)gHelperAt) {  // G-Helper quit
      gHelperExited();
      continue;
    }
    if (steamAt >= 0 && r == WAIT_OBJECT_0 + (DWORD)steamAt) {  // Steam's registry key: a game started or ended?
      steamKeyChanged();
      continue;
    }
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
      if (m.message == WM_QUIT) { running = false; break; }
      TranslateMessage(&m);
      DispatchMessageW(&m);
    }
  }
  if (gSettingsWatch != INVALID_HANDLE_VALUE) FindCloseChangeNotification(gSettingsWatch);
  endDrag();
  if (gCurveDirty) curveSave();
  if (remap) {
    PostThreadMessageW(remapThreadId, WM_QUIT, 0, 0);
    WaitForSingleObject(remap, 2000);
  }
  return 0;
}

int WINAPI wWinMain(HINSTANCE a, HINSTANCE b, PWSTR c, int d) {
  helpInit();  // settings.yaml's explanations, from the tooltips
  (void)a; (void)b; (void)c; (void)d;
  return run();
}
