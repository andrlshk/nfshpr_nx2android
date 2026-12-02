// Android port: the host front end (dm/host/front.h), in two forms.
//   dmhost executable (adb shell): headless, the guest runs on the calling thread as on the Mac without DM_WINDOW; no window, no input, no text entry.
//   libdmhost.so in the app (a NativeActivity, no Java): ANativeActivity_onCreate lays out the game's files in the app's external files folder
//   (/sdcard/Android/data/<package>/files: mods/ = the rewritten modules, RomFS/ (or env.txt's DM_ROMFS: romfs_readable), shaders.dmsv; env.txt = KEY=VALUE switches; log.txt = the log), keeps saves in
//   internal storage, and starts the host on a thread of its own. The window goes to the Vulkan backend's swapchain (dm_front_window); game controllers
//   (KEYCODE_BUTTON_*, sticks, triggers, hat) feed player 1's pad; touches go to the game's touch screen; shaking the device shakes player 1's controller and turning it turns
//   the controller's six-axis sensor (the gyroscope);
//   leaving and coming back pauses as on iOS.
#include "dm.h"
#include "front.h"
#include "dm_input.h"
#include "overlay_layout.h"
#include "nfshpr_hud.h"
#include "saves_android.h"
#include <math.h>
#include <time.h>
#include <android/asset_manager.h>
#include <android/configuration.h>
#include <android/input.h>
#include "external_input_event.h"
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/window.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/sensor.h>
#include <errno.h>
#include <dlfcn.h>
#include <dirent.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void front_run(void (*guest)(void)) { guest(); }
void *front_metal_layer(void) { return NULL; }
int front_screen_max_fps(void) { return 0; }
void front_screen_match(int fps) { (void)fps; }
// front_text_input (the game's software keyboard, hle_swkbd.c) is further down, with the text entry

// ---------------- the app ----------------
static ANativeActivity *g_act;
AAssetManager *dm_front_assets(void) { return g_act ? g_act->assetManager : NULL; }   // the APK's assets (overlay_theme.c: the gamepad's theme)
static pthread_mutex_t g_win_mu = PTHREAD_MUTEX_INITIALIZER;
static ANativeWindow *g_win, *g_external_win;
static _Atomic int g_external_active;
static _Atomic unsigned g_external_epoch;
static _Atomic uint64_t g_ext_buttons, g_ext_presses;
static _Atomic int g_ext_lx, g_ext_ly, g_ext_rx, g_ext_ry, g_ext_menu;
ANativeWindow *dm_front_window(void) { pthread_mutex_lock(&g_win_mu); ANativeWindow *w = g_external_win ? g_external_win : g_win; pthread_mutex_unlock(&g_win_mu); return w; }
static ANativeWindow *phone_window(void) { pthread_mutex_lock(&g_win_mu); ANativeWindow *w = g_win; pthread_mutex_unlock(&g_win_mu); return w; }
int dm_external_active(void) { return atomic_load(&g_external_active); }
__attribute__((weak)) void vk_window_lost(void) {}   // the backend lets go of the window's swapchain before the window goes
void dm_overlay_redraw(void);
static void on_window_created(ANativeActivity *a, ANativeWindow *w) { (void)a; pthread_mutex_lock(&g_win_mu); g_win = w; pthread_mutex_unlock(&g_win_mu); dm_overlay_redraw(); }
static void on_window_destroyed(ANativeActivity *a, ANativeWindow *w) { (void)a; (void)w; pthread_mutex_lock(&g_win_mu); g_win = NULL; pthread_mutex_unlock(&g_win_mu); vk_window_lost(); }
JNIEXPORT void JNICALL Java_org_nx2a_ExternalActivity_externalSurface(JNIEnv *env, jclass cls, jobject surface) {
    (void)cls;
    ANativeWindow *next = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    pthread_mutex_lock(&g_win_mu); ANativeWindow *old = g_external_win; g_external_win = next; atomic_fetch_add(&g_external_epoch, 1); atomic_store(&g_external_active, next != NULL); pthread_mutex_unlock(&g_win_mu);
    vk_window_lost();
    if (old) ANativeWindow_release(old);
    if (!next) { atomic_store(&g_ext_buttons, 0); atomic_store(&g_ext_presses, 0); atomic_store(&g_ext_menu, 0); dm_input_set(0, 0, 0, 0, 0); }
}

void dm_focus_set(int st); void dm_audio_suspend(int on); void guest_clock_freeze_for(int reason, int on); void dm_gfx_suspend(int on);
#include <signal.h>

// ---- settings (the pause menu's), kept in the files folder as KEY=VALUE lines ----
static char g_root[512];
static _Atomic int g_set_overlay = 1, g_set_rumble = 1, g_set_fps;   // the gamepad shown; rumble and tap vibration; the frame rate counter (top left)
static _Atomic int g_set_opacity = 60;   // the gamepad's opacity, percent (OV_OPACITY_MIN..MAX: the menu's Opacity slider)
static _Atomic int g_set_grid;   // the layout editor's Snap to grid
static _Atomic int g_set_steer = 1;      // 0: Stick, 1: Buttons, 2: Gamepad (default 1 for NFS)
static _Atomic int g_set_fsr = 1;        // 0: Off, 1: On (FSR 1.0)
static _Atomic int g_set_fsr_sharp = 80; // 0..100% sharpness
static _Atomic int g_launcher_active = 0;
static _Atomic int g_crash_state = 0;    // 1: Crashed, showing crash screen
static char g_crash_reason[128] = "Unknown crash";
static _Atomic int g_log_copied = 0;     // 1: Copied to clipboard
static char g_romfs_path[512] = "";
static _Atomic int g_romfs_ok = 0;

int dm_steer_mode(void) { return atomic_load(&g_set_steer); }
int dm_fsr_enabled(void) { return atomic_load(&g_set_fsr); }
int dm_fsr_sharpness(void) { return atomic_load(&g_set_fsr_sharp); }
int dm_is_launcher_active(void) { return 0; }
int dm_is_crashed(void) { return atomic_load(&g_crash_state); }
const char *dm_crash_reason(void) { return g_crash_reason; }
int dm_log_copied_status(void) { return atomic_load(&g_log_copied); }
const char *dm_romfs_path(void) { return g_romfs_path; }
int dm_romfs_ok(void) { return atomic_load(&g_romfs_ok); }

void dm_copy_log_to_clipboard(void) {
    if (!g_act || !g_act->vm) return;
    char path[700];
    snprintf(path, sizeof path, "%s/log.txt", g_root);
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(path, sizeof path, "%s/log.prev.txt", g_root);
        f = fopen(path, "r");
    }
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    long max_sz = 96 * 1024;
    long start = sz > max_sz ? sz - max_sz : 0;
    fseek(f, start, SEEK_SET);
    char *buf = malloc((size_t)(sz - start + 1));
    if (!buf) { fclose(f); return; }
    size_t rd = fread(buf, 1, (size_t)(sz - start), f);
    buf[rd] = 0;
    fclose(f);

    JavaVM *vm = g_act->vm;
    JNIEnv *E = NULL;
    int attached = 0;
    if ((*vm)->GetEnv(vm, (void**)&E, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->AttachCurrentThread(vm, &E, NULL) == JNI_OK) attached = 1;
        else { free(buf); return; }
    }

    jobject actObj = g_act->clazz;
    jclass actCls = (*E)->GetObjectClass(E, actObj);
    jmethodID getSysServ = actCls ? (*E)->GetMethodID(E, actCls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : NULL;
    jstring sClip = (*E)->NewStringUTF(E, "clipboard");
    jobject clipMgr = getSysServ ? (*E)->CallObjectMethod(E, actObj, getSysServ, sClip) : NULL;

    if (clipMgr) {
        jclass clipDataCls = (*E)->FindClass(E, "android/content/ClipData");
        jmethodID newPlainText = clipDataCls ? (*E)->GetStaticMethodID(E, clipDataCls, "newPlainText", "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;") : NULL;
        jstring label = (*E)->NewStringUTF(E, "NFSHPR_LOG");
        jstring text = (*E)->NewStringUTF(E, buf);
        jobject clipData = newPlainText ? (*E)->CallStaticObjectMethod(E, clipDataCls, newPlainText, label, text) : NULL;

        jclass clipMgrCls = (*E)->GetObjectClass(E, clipMgr);
        jmethodID setPrimaryClip = clipMgrCls ? (*E)->GetMethodID(E, clipMgrCls, "setPrimaryClip", "(Landroid/content/ClipData;)V") : NULL;
        if (setPrimaryClip && clipData) (*E)->CallVoidMethod(E, clipMgr, setPrimaryClip, clipData);
        atomic_store(&g_log_copied, 1);
        LOG("[clipboard] Copied %zu bytes of log to Android Clipboard", rd);
    }
    free(buf);
    if (attached) (*vm)->DetachCurrentThread(vm);
}
// the player's own layout (overlay_layout.h dm_overlay_custom): [0] the saved one (settings.txt ui= rows), [1] the layout editor's while it is open; per layout
// and control: x + 1, y + 1 in 1/10000 of the window's width and height (0 = the layout's place), the size factor in 1/1000 (0 = 1)
static _Atomic int g_cust[2][2][DM_AOV_N][3], g_cust_ver, g_edit;
static const char *const LAYOUT_NAMES[2] = {"tablet", "phone"};
static int ctl_named(const char *n) { for (int i = 0; i < OV_N; i++) if (!strcmp(OV_LAYOUTS[0][i].name, n)) return i; return -1; }
int dm_opmode(void); void dm_set_opmode(int m);   // hle_oe.c: 0 handheld, 1 docked; a change reaches the game as the Switch's operation mode notification
static void settings_load(void) {
    char p[600]; snprintf(p, sizeof p, "%s/settings.txt", g_root); FILE *f = fopen(p, "r"); char line[128];
    if (!f) return;
    while (fgets(line, sizeof line, f)) { int v; if (sscanf(line, "overlay=%d", &v) == 1) atomic_store(&g_set_overlay, v != 0); else if (sscanf(line, "rumble=%d", &v) == 1) atomic_store(&g_set_rumble, v != 0);
        else if (sscanf(line, "fps=%d", &v) == 1) atomic_store(&g_set_fps, v != 0);
        else if (sscanf(line, "steer=%d", &v) == 1) atomic_store(&g_set_steer, v < 0 ? 0 : v > 2 ? 2 : v);
        else if (sscanf(line, "fsr=%d", &v) == 1) { atomic_store(&g_set_fsr, v != 0); setenv("DM_VK_FSR", v ? "1" : "0", 1); }
        else if (sscanf(line, "fsr_sharp=%d", &v) == 1) { atomic_store(&g_set_fsr_sharp, v < 0 ? 0 : v > 100 ? 100 : v); char buf[16]; snprintf(buf, sizeof buf, "%.2f", v / 100.0f); setenv("DM_VK_FSR_SHARPNESS", buf, 1); }
        else if (sscanf(line, "docked=%d", &v) == 1) setenv("DM_OPMODE", v ? "1" : "0", 1);   // over env.txt's: the host reads it once, at its first query
        else if (sscanf(line, "opacity=%d", &v) == 1) atomic_store(&g_set_opacity, v < OV_OPACITY_MIN ? OV_OPACITY_MIN : v > OV_OPACITY_MAX ? OV_OPACITY_MAX : v);
        else if (sscanf(line, "grid=%d", &v) == 1) atomic_store(&g_set_grid, v != 0);
        else if (!strncmp(line, "ui=", 3)) {   // ui=<layout>,<control>,<x>,<y>,<size>: x, y in 1/10000 of the window (-1 the layout's place), size in 1/1000
            if (getenv("DM_OVERLAY_PREFER_PROFILE")) continue;
            char lay[16], name[32]; int x, y, z, l, i;
            if (sscanf(line + 3, "%15[^,],%31[^,],%d,%d,%d", lay, name, &x, &y, &z) != 5 || (i = ctl_named(name)) < 0) continue;
            for (l = 0; l < 2 && strcmp(lay, LAYOUT_NAMES[l]); l++) {}
            if (l == 2) continue;
            if (x >= 0 && x <= 10000 && y >= 0 && y <= 10000) { atomic_store(&g_cust[0][l][i][0], x + 1); atomic_store(&g_cust[0][l][i][1], y + 1); }
            if (z >= OVE_SCALE_MIN * 1000 && z <= OVE_SCALE_MAX * 1000) atomic_store(&g_cust[0][l][i][2], z);
        } else if (sscanf(line, "menu_x=%d", &v) == 1 && v >= 0 && v <= 10000) { int m = ctl_named("menu"); for (int l = 0; l < 2 && m >= 0; l++) atomic_store(&g_cust[0][l][m][0], v + 1); }   // before
        else if (sscanf(line, "menu_y=%d", &v) == 1 && v >= 0 && v <= 10000) { int m = ctl_named("menu"); for (int l = 0; l < 2 && m >= 0; l++) atomic_store(&g_cust[0][l][m][1], v + 1); }   // the editor
    }
    fclose(f);
}
static void settings_save(void) {
    char p[600], tmp[610]; snprintf(p, sizeof p, "%s/settings.txt", g_root); snprintf(tmp, sizeof tmp, "%s.new", p);
    FILE *f = fopen(tmp, "w"); if (!f) { LOG("[RED] cannot write %s", tmp); return; }
    fprintf(f, "overlay=%d\nrumble=%d\ndocked=%d\nfps=%d\nopacity=%d\ngrid=%d\nsteer=%d\nfsr=%d\nfsr_sharp=%d\n",
            atomic_load(&g_set_overlay), atomic_load(&g_set_rumble), dm_opmode() != 0, atomic_load(&g_set_fps),
            atomic_load(&g_set_opacity), atomic_load(&g_set_grid), atomic_load(&g_set_steer), atomic_load(&g_set_fsr), atomic_load(&g_set_fsr_sharp));
    if (!getenv("DM_OVERLAY_PREFER_PROFILE")) {
        for (int l = 0; l < 2; l++) for (int i = 0; i < OV_N; i++) {
            _Atomic int *c = g_cust[0][l][i]; int x = atomic_load(&c[0]), y = atomic_load(&c[1]), z = atomic_load(&c[2]);
            if ((x && y) || z) fprintf(f, "ui=%s,%s,%d,%d,%d\n", LAYOUT_NAMES[l], OV_LAYOUTS[0][i].name, x && y ? x - 1 : -1, x && y ? y - 1 : -1, z ? z : 1000);
        }
    }
    fclose(f); rename(tmp, p);
}
void dm_haptics_android_start(ANativeActivity *act, int on); void dm_haptics_android_tap(void); void dm_haptics_android_device(int id); void dm_haptics_android_set(int on);
void dm_haptics_suspend(unsigned reason, int suspended);
__attribute__((weak)) void dm_overlay_redraw(void) {}   // the backend presents the last frame again (the pause menu changed while the game is held)

// ---- holding the game: in the background and while the pause menu is open. Its clock reads wait (reason 1) and its audio goes to the silent sink ----
static _Atomic int g_running, g_bg, g_menu;
static pthread_mutex_t g_hold_mu = PTHREAD_MUTEX_INITIALIZER; static int g_held;
static _Atomic int g_tx_on;   // text entry open (front_text_input): the game is held as by the menu
static void hold_sync(void) {
    pthread_mutex_lock(&g_hold_mu);
    int want = atomic_load(&g_bg) || atomic_load(&g_menu) || atomic_load(&g_tx_on);
    if (want != g_held) { g_held = want; if (want) { dm_movie_hold(1); dm_audio_suspend(1); guest_clock_freeze_for(1, 1); } else { guest_clock_freeze_for(1, 0); dm_audio_suspend(0); dm_movie_hold(0); } }
    pthread_mutex_unlock(&g_hold_mu);
}
static void shake_sensor(int on);   // the accelerometer, off in the background (input, below)
static void hud_touch_reset(void);
static void go_background(void) { if (!atomic_load(&g_running) || atomic_exchange(&g_bg, 1)) return; hud_touch_reset(); dm_focus_set(2); dm_focus_set(3);   // through OutOfFocus, as a game sees HOME and then the suspension (front_mac.m does the same)
    hold_sync(); dm_gfx_suspend(1); shake_sensor(0); }
static void settings_reload_live(void) {
    // Reload live-adjustable settings from settings.txt and env.txt when returning from in-game Launcher Settings
    char p[600]; snprintf(p, sizeof p, "%s/settings.txt", g_root); FILE *f = fopen(p, "r"); char line[256];
    if (f) {
        while (fgets(line, sizeof line, f)) {
            int v;
            if (sscanf(line, "overlay=%d", &v) == 1) atomic_store(&g_set_overlay, v != 0);
            else if (sscanf(line, "rumble=%d", &v) == 1) { atomic_store(&g_set_rumble, v != 0); dm_haptics_android_set(v != 0); }
            else if (sscanf(line, "fps=%d", &v) == 1) atomic_store(&g_set_fps, v != 0);
            else if (sscanf(line, "steer=%d", &v) == 1) atomic_store(&g_set_steer, v < 0 ? 0 : v > 2 ? 2 : v);
            else if (sscanf(line, "fsr=%d", &v) == 1) { atomic_store(&g_set_fsr, v != 0); setenv("DM_VK_FSR", v ? "1" : "0", 1); }
            else if (sscanf(line, "fsr_sharp=%d", &v) == 1) {
                v = v < 0 ? 0 : v > 100 ? 100 : v;
                atomic_store(&g_set_fsr_sharp, v);
                char buf[16]; snprintf(buf, sizeof buf, "%.2f", v / 100.0f); setenv("DM_VK_FSR_SHARPNESS", buf, 1);
            }
            else if (sscanf(line, "docked=%d", &v) == 1) { dm_set_opmode(v ? 1 : 0); }
            else if (sscanf(line, "opacity=%d", &v) == 1) atomic_store(&g_set_opacity, v < OV_OPACITY_MIN ? OV_OPACITY_MIN : v > OV_OPACITY_MAX ? OV_OPACITY_MAX : v);
        }
        fclose(f);
    }
    snprintf(p, sizeof p, "%s/env.txt", g_root); f = fopen(p, "r");
    if (f) {
        static const char *const live_keys[] = {
            "DM_VK_NOCULL", "DM_VK_FLIP_FRONT", "DM_VK_FSR", "DM_VK_FSR_SHARP",
            "DM_FPS_PIN", "DM_WINDOW_FPS", "DM_VK_MAX_ANISO", "DM_VK_TEX_LOD_BIAS",
            "DM_VK_REFL_SKIP", "DM_VK_MIRROR_SKIP", "DM_VK_CB_DRAWS", "DM_VK_SUBMIT_SPLIT",
            "DM_VK_BAR_KEEP", "DM_VK_ASYNC_PIPE", NULL
        };
        while (fgets(line, sizeof line, f)) {
            char *e = line + strlen(line); while (e > line && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
            if (!line[0] || line[0] == '#') continue;
            char *eq = strchr(line, '='); if (!eq) continue; *eq = 0;
            for (int i = 0; live_keys[i]; i++) {
                if (!strcmp(line, live_keys[i])) { setenv(line, eq + 1, 1); break; }
            }
        }
        fclose(f);
    }
    extern void vk_samplers_invalidate(void) __attribute__((weak));
    if (vk_samplers_invalidate) vk_samplers_invalidate();
    dm_overlay_redraw();
    LOG("[menu] live settings reloaded from launcher config (fsr=%d sharp=%d%% docked=%d nocull=%s flip_front=%s)",
        atomic_load(&g_set_fsr), atomic_load(&g_set_fsr_sharp), dm_opmode() != 0,
        getenv("DM_VK_NOCULL") ? getenv("DM_VK_NOCULL") : "0",
        getenv("DM_VK_FLIP_FRONT") ? getenv("DM_VK_FLIP_FRONT") : "0");
}
static void open_launcher_settings(ANativeActivity *act) {
    if (!act || !act->vm || !act->clazz) return;
    JavaVM *vm = act->vm; JNIEnv *E = NULL; int detach = 0;
    if ((*vm)->GetEnv(vm, (void **)&E, JNI_VERSION_1_6) != JNI_OK || !E) {
        if ((*vm)->AttachCurrentThread(vm, &E, NULL) != JNI_OK || !E) return;
        detach = 1;
    }
    do {
        jobject a = act->clazz;
        jclass cA = (*E)->GetObjectClass(E, a);
        jclass cI = (*E)->FindClass(E, "android/content/Intent");
        if (!cA || !cI || (*E)->ExceptionCheck(E)) break;
        jmethodID mNew = (*E)->GetMethodID(E, cI, "<init>", "()V");
        jmethodID mSetCls = (*E)->GetMethodID(E, cI, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;");
        jmethodID mPutBool = (*E)->GetMethodID(E, cI, "putExtra", "(Ljava/lang/String;Z)Landroid/content/Intent;");
        jmethodID mPutStr = (*E)->GetMethodID(E, cI, "putExtra", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;");
        jmethodID mAddFlags = (*E)->GetMethodID(E, cI, "addFlags", "(I)Landroid/content/Intent;");
        jmethodID mPkg = (*E)->GetMethodID(E, cA, "getPackageName", "()Ljava/lang/String;");
        jmethodID mStart = (*E)->GetMethodID(E, cA, "startActivity", "(Landroid/content/Intent;)V");
        if (!mNew || !mSetCls || !mPutBool || !mPutStr || !mAddFlags || !mPkg || !mStart || (*E)->ExceptionCheck(E)) break;
        jstring pkg = (*E)->CallObjectMethod(E, a, mPkg);
        jobject it = (*E)->NewObject(E, cI, mNew);
        if (!pkg || !it || (*E)->ExceptionCheck(E)) break;
        (*E)->CallObjectMethod(E, it, mSetCls, pkg, (*E)->NewStringUTF(E, "org.nx2a.nfshpr.launcher.MainActivity"));
        (*E)->CallObjectMethod(E, it, mPutBool, (*E)->NewStringUTF(E, "in_game"), (jboolean)JNI_TRUE);
        (*E)->CallObjectMethod(E, it, mPutStr, (*E)->NewStringUTF(E, "screen"), (*E)->NewStringUTF(E, "graphics"));
        (*E)->CallObjectMethod(E, it, mAddFlags, (jint)(0x10000000 | 0x20000000)); /* NEW_TASK | SINGLE_TOP */
        (*E)->CallVoidMethod(E, a, mStart, it);
        if (!(*E)->ExceptionCheck(E)) LOG("[menu] opened launcher settings overlay (in-game)");
    } while (0);
    if ((*E)->ExceptionCheck(E)) (*E)->ExceptionClear(E);
    if (detach) (*vm)->DetachCurrentThread(vm);
}
static void go_foreground(void) { if (!atomic_load(&g_running) || !atomic_exchange(&g_bg, 0)) return; hud_touch_reset(); settings_reload_live(); dm_gfx_suspend(0); hold_sync(); dm_focus_set(2); shake_sensor(1); }
static void on_pause(ANativeActivity *a) { (void)a; go_background(); }
// Back in front, the game is out of focus until the window has the input focus again (Android sends it after onResume): without this it stayed OutOfFocus for good,
// and Blasphemous 2's Unity, which asks for focus notifications, kept its title paused and ignored every press after a trip to another app. A window losing focus while in
// front (a system dialog, the notification shade) is OutOfFocus as on the Switch's HOME overlay
static void on_window_focus(ANativeActivity *a, int focused) { (void)a; if (atomic_load(&g_running) && !atomic_load(&g_bg)) dm_focus_set(focused ? 1 : 2); }
// A save manager's request, or a RomFS the app cannot read (romfs_readable), asked the app to end (ANativeActivity_onCreate): Activity.finish() when it is resumed, through JNI on the main thread.
// ANativeActivity_finish, from onCreate or from here, left the activity on the screen (Y700, Android 16), and porter's am start -W waited out its timeout
static int g_quit;
static void act_finish(ANativeActivity *a) {
    JNIEnv *E = a->env; jclass c = (*E)->GetObjectClass(E, a->clazz); jmethodID m = c ? (*E)->GetMethodID(E, c, "finish", "()V") : NULL;
    if (m) (*E)->CallVoidMethod(E, a->clazz, m);
    if (!m || (*E)->ExceptionCheck(E)) { (*E)->ExceptionClear(E); LOG("[RED] Activity.finish() failed: the app ends itself"); _exit(0); }
}
static void on_resume(ANativeActivity *a) { if (g_quit) { act_finish(a); return; } go_foreground(); }
static void on_destroy(ANativeActivity *a) { (void)a; _exit(0); }   // one game per process

// ---- input ----
static AInputQueue *g_queue; static ALooper *g_ilooper;
// Java's dialog has its own input channel; hand its events to the normal input thread.
typedef struct ext_touch { const AInputEvent *event; struct ext_touch *next; unsigned epoch; } ext_touch;
static pthread_mutex_t g_ext_touch_mu = PTHREAD_MUTEX_INITIALIZER;
static ext_touch *g_ext_touch_head, *g_ext_touch_tail;
static _Atomic int g_ext_touch_enabled;
typedef const AInputEvent *(*motion_from_java_fn)(JNIEnv *, jobject);
typedef const AInputEvent *(*key_from_java_fn)(JNIEnv *, jobject);
typedef void (*input_release_fn)(const AInputEvent *);
static motion_from_java_fn g_motion_from_java;
static key_from_java_fn g_key_from_java;
static input_release_fn g_input_release;
static pthread_once_t g_ext_touch_once = PTHREAD_ONCE_INIT;
static void ext_touch_init(void) {
    g_motion_from_java = (motion_from_java_fn)dlsym(RTLD_DEFAULT, "AMotionEvent_fromJava");
    g_key_from_java = (key_from_java_fn)dlsym(RTLD_DEFAULT, "AKeyEvent_fromJava");
    g_input_release = (input_release_fn)dlsym(RTLD_DEFAULT, "AInputEvent_release");
}
static jboolean external_event(JNIEnv *env, jobject java_event, int key, int touch) {
    pthread_once(&g_ext_touch_once, ext_touch_init);
    if (!java_event || !dm_external_active() || !g_input_release || (key ? !g_key_from_java : !g_motion_from_java)) return JNI_FALSE;
    unsigned epoch = atomic_load(&g_external_epoch);
    const AInputEvent *event = key ? g_key_from_java(env, java_event) : g_motion_from_java(env, java_event);
    ext_touch *item = event ? malloc(sizeof *item) : NULL;
    if (!item) { if (event) g_input_release(event); return JNI_FALSE; }
    *item = (ext_touch){event, NULL, epoch};
    pthread_mutex_lock(&g_ext_touch_mu);
    if (g_ext_touch_tail && g_ext_touch_tail->epoch == item->epoch && external_moves_match(g_ext_touch_tail->event, event)) {
        g_input_release(g_ext_touch_tail->event); g_ext_touch_tail->event = event; free(item);
    } else {
        if (g_ext_touch_tail) g_ext_touch_tail->next = item; else g_ext_touch_head = item;
        g_ext_touch_tail = item;
    }
    if (touch) atomic_store(&g_ext_touch_enabled, 1);
    pthread_mutex_unlock(&g_ext_touch_mu);
    if (g_ilooper) ALooper_wake(g_ilooper);
    return JNI_TRUE;
}
JNIEXPORT jboolean JNICALL Java_org_nx2a_ExternalActivity_externalTouch(JNIEnv *env, jclass cls, jobject event) { (void)cls; return external_event(env, event, 0, 1); }
JNIEXPORT jboolean JNICALL Java_org_nx2a_ExternalActivity_externalControllerKey(JNIEnv *env, jclass cls, jobject event) { (void)cls; return external_event(env, event, 1, 0); }
JNIEXPORT jboolean JNICALL Java_org_nx2a_ExternalActivity_externalControllerMotion(JNIEnv *env, jclass cls, jobject event) { (void)cls; return external_event(env, event, 0, 0); }
void dm_audio_route_device(int32_t id);
JNIEXPORT void JNICALL Java_org_nx2a_ExternalActivity_externalAudio(JNIEnv *env, jclass cls, jint id) { (void)env; (void)cls; dm_audio_route_device(id); }
JNIEXPORT void JNICALL Java_org_nx2a_ExternalActivity_externalHaptic(JNIEnv *env, jclass cls) { (void)env; (void)cls; dm_haptics_android_tap(); }
JNIEXPORT void JNICALL Java_org_nx2a_ExternalActivity_externalInput(JNIEnv *env, jclass cls, jlong buttons, jint lx, jint ly, jint rx, jint ry, jboolean menu) {
    (void)env; (void)cls;
    uint64_t old = atomic_exchange(&g_ext_buttons, (uint64_t)buttons);
    atomic_fetch_or(&g_ext_presses, (uint64_t)buttons & ~old);
    if (((uint64_t)buttons & ~old) || menu) dm_haptics_android_tap();
    atomic_store(&g_ext_lx, lx); atomic_store(&g_ext_ly, ly); atomic_store(&g_ext_rx, rx); atomic_store(&g_ext_ry, ry);
    if (menu) atomic_fetch_add(&g_ext_menu, 1);
    if (g_ilooper) ALooper_wake(g_ilooper);
}
static uint64_t g_btn; static float g_ax[8]; static int g_pad_used;   // lx ly rx ry lt rt hatx haty
static uint64_t key_bit(int32_t k) {   // Nintendo layout by position: the bottom face button is B, the right one A (as the iOS front end maps)
    switch (k) {
    case AKEYCODE_BUTTON_A: return DM_BTN_B; case AKEYCODE_BUTTON_B: return DM_BTN_A; case AKEYCODE_BUTTON_X: return DM_BTN_Y; case AKEYCODE_BUTTON_Y: return DM_BTN_X;
    case AKEYCODE_BUTTON_L1: return DM_BTN_L; case AKEYCODE_BUTTON_R1: return DM_BTN_R; case AKEYCODE_BUTTON_L2: return DM_BTN_ZL; case AKEYCODE_BUTTON_R2: return DM_BTN_ZR;
    case AKEYCODE_BUTTON_THUMBL: return DM_BTN_LS; case AKEYCODE_BUTTON_THUMBR: return DM_BTN_RS; case AKEYCODE_BUTTON_START: return DM_BTN_PLUS; case AKEYCODE_BUTTON_SELECT: return DM_BTN_MINUS;
    case AKEYCODE_DPAD_UP: return DM_BTN_UP; case AKEYCODE_DPAD_DOWN: return DM_BTN_DOWN; case AKEYCODE_DPAD_LEFT: return DM_BTN_LEFT; case AKEYCODE_DPAD_RIGHT: return DM_BTN_RIGHT;
    default: return 0;
    }
}
static int32_t axis(float v) { if (v > -0.12f && v < 0.12f) return 0; return (int32_t)(v * DM_STICK_MAX); }
static uint64_t g_shake_btn;   // DM_BTN_SHAKE while the device is being shaken (below); input thread only
static void pad_publish(void) {
    uint64_t b = g_btn | g_shake_btn;
    if (g_ax[4] > 0.5f) b |= DM_BTN_ZL; if (g_ax[5] > 0.5f) b |= DM_BTN_ZR;
    if (g_ax[6] < -0.5f) b |= DM_BTN_LEFT; if (g_ax[6] > 0.5f) b |= DM_BTN_RIGHT; if (g_ax[7] < -0.5f) b |= DM_BTN_UP; if (g_ax[7] > 0.5f) b |= DM_BTN_DOWN;
    dm_pad_set(b, axis(g_ax[0]), -axis(g_ax[1]), axis(g_ax[2]), -axis(g_ax[3]));   // Android's y grows downward, the Switch's upward
}
// ---- the on-screen gamepad (overlay_layout.h): a pointer that goes down on a control keeps it until it lifts; every other pointer is the game's touch screen ----
static _Atomic int g_overlay = 1;   // shown until a physical controller is used, again at the next touch (when the player has it on)
static _Atomic int g_pads;          // controllers attached and used (pad_watch): while there is one, nothing of the gamepad is shown, the menu button neither
static _Atomic int g_pad_in = -1;   // the device that last sent a controller's input (handle_event), which pad_watch then counts
static _Atomic int g_knob[2][2];    // the sticks' knob offsets, in 1/10000 of the stick radius
static _Atomic int64_t g_press_t[16], g_menu_t, g_stick_t[2];   // when each overlay button (by DM_BTN_* bit), the menu button and each stick went down, 0 = not held
static uint64_t g_touch_btn;        // the overlay buttons held, as of the last touch event
static int64_t mono_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec; }
__attribute__((weak)) int dm_is_in_race(void) { return 1; }
int dm_overlay_visible(void) {
    if (atomic_load(&g_pads) || atomic_load(&g_set_steer) == 2) return 0;
    if (!atomic_load(&g_set_overlay) || !atomic_load(&g_overlay)) return 2;
    if (dm_is_in_race && !dm_is_in_race() && !atomic_load(&g_edit)) return 2;
    return 1;
}
int dm_overlay_layout(void) {   // the phone's layout in a window at least OV_PHONE_ASPECT wide for its height (overlay_layout.h)
    static int last_w = -1, last_h = -1, phone;
    ANativeWindow *w = phone_window(); int ww = w ? ANativeWindow_getWidth(w) : 0, wh = w ? ANativeWindow_getHeight(w) : 0;
    if (ww != last_w || wh != last_h) { last_w = ww; last_h = wh; phone = ov_layout_for_size(ww, wh);
        if (wh > 0) LOG("[overlay] window %dx%d: the %s layout", ww, wh, phone ? "phone" : "tablet"); }
    return phone;
}
int dm_overlay_custom(int layout, int ctl, float *x, float *y, float *s) {   // (the editor's own while it is open)
    if (layout < 0 || layout > 1 || ctl < 0 || ctl >= OV_N) return 0;
    _Atomic int *c = g_cust[atomic_load(&g_edit) ? 1 : 0][layout][ctl]; int cx = atomic_load(&c[0]), cy = atomic_load(&c[1]), z = atomic_load(&c[2]);
    *s = z ? z / 1000.0f : 1;
    if (!cx || !cy) return 0;
    *x = (cx - 1) / 10000.0f; *y = (cy - 1) / 10000.0f; return 1;
}
int dm_overlay_custom_ver(void) { return atomic_load(&g_cust_ver); }
float dm_overlay_opacity(void) { return atomic_load(&g_set_opacity) / 100.0f; }
static void cust_place(int set, int l, int i, float x, float y) { atomic_store(&g_cust[set][l][i][0], 1 + (int)lroundf(x * 10000)); atomic_store(&g_cust[set][l][i][1], 1 + (int)lroundf(y * 10000)); }
int64_t dm_overlay_pressed(int ctl, uint64_t bit) {
    if (ctl < 0 || ctl >= OV_N) return 0;
    if (OV_CTLS[ctl].kind == OV_MENU) return atomic_load(&g_menu_t);
    if (OV_CTLS[ctl].kind == OV_STICK_L || OV_CTLS[ctl].kind == OV_STICK_R) return atomic_load(&g_stick_t[OV_CTLS[ctl].kind == OV_STICK_R]);
    if (OV_CTLS[ctl].kind == OV_BUTTON) bit = OV_CTLS[ctl].btn;
    return bit && bit < 1u << 16 ? atomic_load(&g_press_t[__builtin_ctzll(bit)]) : 0;
}
static int g_dpi;   // the display's density (AConfiguration), 0 = unknown
float dm_overlay_scale(void) {
    static int last_w = -1, last_h = -1; static float s = 1;
    ANativeWindow *w = phone_window(); int ww = w ? ANativeWindow_getWidth(w) : 0, h = w ? ANativeWindow_getHeight(w) : 0;
    if (h != last_h || ww != last_w) { last_w = ww; last_h = h; s = 1;   // (the width picks the layout, whose buttons are sized for its form factor)
        float face = 0.1f; const ov_ctl *L = OV_CTLS; for (int i = 0; i < OV_N; i++) if (L[i].kind == OV_BUTTON && L[i].btn == DM_BTN_A) face = L[i].w;   // A's width, in window heights
        if (h > 0 && g_dpi > 0 && g_dpi < 0xfffe) { float mm = face * (float)h / (float)g_dpi * 25.4f; s = OV_MIN_MM / mm; if (s < 1) s = 1; if (s > 1.45f) s = 1.45f; }   // (more and the face buttons touch)
        LOG("[overlay] window %dx%d, density %d dpi: face buttons %.1f mm, controls x%.2f", ww, h, g_dpi, h > 0 && g_dpi > 0 && g_dpi < 0xfffe ? face * h / g_dpi * 25.4f : 0, s); }
    return s;
}
void dm_overlay_knob(int stick, float *dx, float *dy) { *dx = atomic_load(&g_knob[stick][0]) / 10000.0f; *dy = atomic_load(&g_knob[stick][1]) / 10000.0f; }
// Geometry and state come from the same tables and saved settings as native hit-testing.
JNIEXPORT jfloatArray JNICALL Java_org_nx2a_ExternalActivity_externalOverlay(JNIEnv *env, jclass cls, jint width, jint height) {
    (void)cls;
    if (width <= 0 || height <= 0) return NULL;
    int layout = ov_layout_for_size(width, height);
    jfloat values[5 + OV_N * 9];
    int state = dm_menu_state();
    values[0] = layout; values[1] = dm_overlay_scale(); values[2] = dm_overlay_opacity(); values[3] = state < 0 ? -1 : state & 0xffffff;
    for (int i = 0; i < OV_N; i++) {
        const ov_ctl *c = &OV_LAYOUTS[layout][i]; float b[4], kx = 0, ky = 0;
        ov_box(c, (float)width, (float)height, b);
        if (c->kind == OV_STICK_L || c->kind == OV_STICK_R) dm_overlay_knob(c->kind == OV_STICK_R, &kx, &ky);
        uint64_t held = 0;
        if (c->kind == OV_DPAD) { for (int d = 0; d < 4; d++) if (dm_overlay_pressed(i, OV_DPAD_BITS[d])) held |= 1u << d; }
        else if (dm_overlay_pressed(i, 0)) held = 1;
        jfloat *v = &values[4 + i * 9];
        v[0] = c->kind; v[1] = b[0]; v[2] = b[1]; v[3] = b[2]; v[4] = b[3]; v[5] = (jfloat)held; v[6] = kx; v[7] = ky; v[8] = ov_cscale(c);
    }
    values[4 + OV_N * 9] = dm_overlay_visible();
    jfloatArray out = (*env)->NewFloatArray(env, (jsize)(5 + OV_N * 9));
    if (out) (*env)->SetFloatArrayRegion(env, out, 0, (jsize)(5 + OV_N * 9), values);
    return out;
}
static int g_ptr_ctl[32];   // pointer id → control index + 1 (0 = the touch screen)
static int ctl_at(float x, float y, float W, float H) {   // the control under (x, y) in pixels, -1 if none (in the layout editor: every control, shown or not)
    int best = -1, vis = atomic_load(&g_edit) ? 1 : dm_overlay_visible(), shown = vis == 1; float bd = 1e9f;
    if (!vis) return -1;   // a controller is attached: every touch is the game's
    for (int i = 0; i < OV_N; i++) {
        const ov_ctl *c = &OV_CTLS[i]; if (!shown && c->kind != OV_MENU) continue;   // hidden: only the menu button answers
        float b[4]; ov_box(c, W, H, b);
        float d = ov_sdf(c, b, x - b[0], y - b[1]), reach = ov_reach(c, b, H), m = fminf(b[2], b[3]);
        if (d < reach && (d + m) / (m + reach) < bd) { bd = (d + m) / (m + reach); best = i; }   // between two, the one the touch is deeper into, for its size
    }
    if (shown && !atomic_load(&g_edit) && (best < 0 || (OV_CTLS[best].kind == OV_BUTTON && (OV_CTLS[best].btn & (DM_BTN_A | DM_BTN_B | DM_BTN_X | DM_BTN_Y))))) {
        uint64_t pair = ov_face_combo(OV_CTLS, x, y, W, H);
        if (pair) for (int i = 0; i < OV_N; i++) if (OV_CTLS[i].kind == OV_BUTTON && (OV_CTLS[i].btn & pair)) return i;
    }
    return best;
}
// dragging the menu button: the pointer holding it, whether it has moved past OV_DRAG_SLOP, where it went down and the finger's offset from the button's centre
static struct { int id, moved; float x0, y0, gx, gy; } g_drag = {-1};
static void menu_grab(int id, const ov_ctl *m, float x, float y, float W, float H) {
    float b[4]; ov_box(m, W, H, b);
    g_drag.id = id; g_drag.moved = 0; g_drag.x0 = x; g_drag.y0 = y; g_drag.gx = b[0] - x; g_drag.gy = b[1] - y;
}
static void menu_drag(const ov_ctl *m, float x, float y, float W, float H) {   // the button follows the finger once it has moved, kept whole on the screen
    if (!g_drag.moved && hypotf(x - g_drag.x0, y - g_drag.y0) < OV_DRAG_SLOP * H) return;
    g_drag.moved = 1;
    float b[4]; ov_box(m, W, H, b);
    float px = ov_drag_pos(x + g_drag.gx, b[2], W, 0), py = ov_drag_pos(y + g_drag.gy, b[3], H, 0); int l, i = ov_index(m, &l);
    cust_place(0, l, i, px / W, py / H); atomic_fetch_add(&g_cust_ver, 1);
}

// ---- controllers attached: InputDevice's list, read once a second through JNI (a code-less NativeActivity has no InputManager listener). A device counts
// when it is a gamepad or a joystick and not virtual (the tablet's own keys, touch screen and pen are neither), and once it has sent input: Xiaomi phones
// keep a system device "uinput-xiaomi" attached for good that says it is a gamepad and sends nothing, which hid the gamepad and its menu button (issue #22).
// While one is attached nothing of the gamepad is shown and every touch is the game's; its keys open the menu (Back, Mode, Menu: handle_event). When the
// last one goes, the gamepad comes back ----
static int jx(JNIEnv *E) { if (!(*E)->ExceptionCheck(E)) return 0; (*E)->ExceptionClear(E); return 1; }
static void *pad_watch(void *a) {
    JavaVM *vm = a; JNIEnv *E; pthread_setname_np(pthread_self(), "padwatch");
    if ((*vm)->AttachCurrentThread(vm, &E, NULL) != JNI_OK) { LOG("[RED] [input] cannot attach to the Java VM: attached controllers are not watched"); return NULL; }
    jclass cID = (*E)->FindClass(E, "android/view/InputDevice");
    jmethodID mIds = cID ? (*E)->GetStaticMethodID(E, cID, "getDeviceIds", "()[I") : NULL, mGet = cID ? (*E)->GetStaticMethodID(E, cID, "getDevice", "(I)Landroid/view/InputDevice;") : NULL;
    jmethodID mSrc = cID ? (*E)->GetMethodID(E, cID, "getSources", "()I") : NULL, mVirt = cID ? (*E)->GetMethodID(E, cID, "isVirtual", "()Z") : NULL;
    jmethodID mName = cID ? (*E)->GetMethodID(E, cID, "getName", "()Ljava/lang/String;") : NULL;
    jmethodID mVen = cID ? (*E)->GetMethodID(E, cID, "getVendorId", "()I") : NULL, mProd = cID ? (*E)->GetMethodID(E, cID, "getProductId", "()I") : NULL;
    if (jx(E) || !mIds || !mGet || !mSrc || !mVirt || !mName || !mVen || !mProd) { LOG("[RED] [input] InputDevice methods missing: attached controllers are not watched"); return NULL; }
    int prev[16], used[16], np = 0;
    for (;;) {
        int ids[16], on[16], n = 0, nu = 0, in = atomic_load(&g_pad_in);
        jintArray arr = (*E)->CallStaticObjectMethod(E, cID, mIds);
        if (!jx(E) && arr) {
            jsize len = (*E)->GetArrayLength(E, arr); jint *v = (*E)->GetIntArrayElements(E, arr, NULL);
            for (jsize i = 0; v && i < len && n < 16; i++) {
                jobject d = (*E)->CallStaticObjectMethod(E, cID, mGet, v[i]); if (jx(E) || !d) continue;
                jint src = (*E)->CallIntMethod(E, d, mSrc); jboolean virt = (*E)->CallBooleanMethod(E, d, mVirt);
                if (!jx(E) && !virt && ((src & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD || (src & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK)) {
                    int known = 0, was = 0; for (int k = 0; k < np; k++) if (prev[k] == v[i]) { known = 1; was = used[k]; }
                    ids[n] = v[i]; on[n] = was || v[i] == in; nu += on[n];
                    if (!known) {
                        jstring s = (*E)->CallObjectMethod(E, d, mName); const char *nm = !jx(E) && s ? (*E)->GetStringUTFChars(E, s, NULL) : NULL;
                        jint ven = (*E)->CallIntMethod(E, d, mVen), prod = (*E)->CallIntMethod(E, d, mProd); jx(E);
                        LOG("[input] controller attached: %s (device %d, sources 0x%x, %04x:%04x): the gamepad is hidden once it is used", nm ? nm : "?", v[i], src, ven, prod);
                        if (nm) (*E)->ReleaseStringUTFChars(E, s, nm);
                        if (s) (*E)->DeleteLocalRef(E, s);
                    }
                    if (on[n] && !was) LOG("[input] controller in use (device %d): the gamepad is hidden", v[i]);
                    n++;
                }
                (*E)->DeleteLocalRef(E, d);
            }
            if (v) (*E)->ReleaseIntArrayElements(E, arr, v, JNI_ABORT);
            (*E)->DeleteLocalRef(E, arr);
        }
        for (int k = 0; k < np; k++) { int still = 0; for (int i = 0; i < n; i++) still |= ids[i] == prev[k]; if (!still) LOG("[input] controller detached (device %d)", prev[k]); }
        if (atomic_exchange(&g_pads, nu) && !nu) {   // the last one went: the gamepad again, and the device's motor for rumble
            atomic_store(&g_overlay, 1); dm_haptics_android_device(-1);
            LOG("[input] no controller in use: the gamepad is shown");
        }
        memcpy(prev, ids, sizeof ids); memcpy(used, on, sizeof on); np = n;
        sleep(1);
    }
    return NULL;
}

// ---- the pause menu: the game is held while it is open; touches and a controller's keys go to it. Two tabs (overlay_layout.h OVM_TAB_ITEMS): the gamepad's
// settings (shown, opacity, the layout editor, rumble) and the game's (the frame rate counter, the mode, exporting and importing the save); Resume under them ----
static _Atomic int g_menu_hi = -1, g_menu_tab;   // the highlighted row (a controller's selection, or the row a finger is on), -1 none; the open tab
static int g_menu_ptr = -1, g_menu_row = -2;   // the pointer pressing in the menu, and the row it went down on (-3 the menu button)
static pthread_mutex_t g_hud_mu = PTHREAD_MUTEX_INITIALIZER;
static hud_btn_t g_hud_btns[HUD_LAYER_COUNT][HUD_MAX_BTNS];
static int g_hud_counts[HUD_LAYER_COUNT];
#if DM_GAME_PROGRAM_ID == 0x0100DBF01000A000ULL
static _Atomic int g_hud_layer = HUD_LAYER_MENU;
static _Atomic int g_hud_drive_layer = HUD_LAYER_RACER;
#else
static _Atomic int g_hud_layer = HUD_LAYER_MENU;
static _Atomic int g_hud_drive_layer = HUD_LAYER_COP;
#endif
static _Atomic int g_hud_last_auto = -1;
static _Atomic uint64_t g_hud_cached_hs = 0;
__attribute__((weak)) int dm_nfshpr_auto_layer(void) { return -1; }
__attribute__((weak)) uint64_t dm_nfshpr_hud_state(void) { return 0; }
static _Atomic int g_hud_ver = 1;
static _Atomic int64_t g_hud_press_t[HUD_MAX_BTNS];
static int g_hud_ptr[32];
static _Atomic int g_hud_stick_x[2], g_hud_stick_y[2];

static void hud_map_id(const char *id, const char *orig_label, int *kind, uint64_t *btn, char *out_label, size_t lcap) {
    *kind = HUD_KIND_BTN;
    *btn = 0;
    const char *lbl = orig_label ? orig_label : "";
    if (!strcmp(id, "steerLeft") || !strcmp(id, "steer_left")) { *kind = HUD_KIND_STEER_L; lbl = "<"; }
    else if (!strcmp(id, "steerRight") || !strcmp(id, "steer_right")) { *kind = HUD_KIND_STEER_R; lbl = ">"; }
    else if (!strcmp(id, "steerStick") || !strcmp(id, "analog_stick") || !strcmp(id, "analogStick") || !strcmp(id, "stickLeft")) { *kind = HUD_KIND_STEER_STICK; lbl = "L"; }
    else if (!strcmp(id, "stickRight")) { *kind = HUD_KIND_STICK_R; lbl = "R"; }
    else if (!strcmp(id, "gas")) { *btn = DM_BTN_ZR; lbl = "GAS"; }
    else if (!strcmp(id, "brake")) { *btn = DM_BTN_ZL; lbl = "BRK"; }
#if DM_GAME_PROGRAM_ID == 0x0100DBF01000A000ULL
    else if (!strcmp(id, "handbrake")) { *btn = DM_BTN_Y; lbl = "HB"; }
    else if (!strcmp(id, "nitro") || !strcmp(id, "boost")) { *btn = DM_BTN_B; lbl = "BST"; }
    else if (!strcmp(id, "showtime")) { *btn = DM_BTN_L | DM_BTN_R; lbl = "SHW"; }
    else if (!strcmp(id, "easydrive")) { *btn = DM_BTN_RIGHT; lbl = "EASY"; }
    else if (!strcmp(id, "camera") || !strcmp(id, "camera_view")) { *btn = DM_BTN_X; lbl = "CAM"; }
    else if (!strcmp(id, "lookBack") || !strcmp(id, "look_back")) { *btn = DM_BTN_L; lbl = "BACK"; }
    else if (!strcmp(id, "reset_car") || !strcmp(id, "reset_track") || !strcmp(id, "resetTrack")) { *btn = DM_BTN_PLUS; lbl = "RST"; }
    else if (!strcmp(id, "world_map") || !strcmp(id, "worldMap")) { *btn = DM_BTN_MINUS; lbl = "MAP"; }
    else if (!strcmp(id, "musicSkip") || !strcmp(id, "next_track") || !strcmp(id, "music_skip")) { *btn = DM_BTN_R; lbl = "DJ"; }
    else if (!strcmp(id, "siren") || !strcmp(id, "horn")) { *btn = DM_BTN_LS; lbl = "SIR"; }
    else if (!strcmp(id, "headlights")) { *btn = DM_BTN_UP; lbl = "LGT"; }
#else
    else if (!strcmp(id, "handbrake")) { *btn = DM_BTN_Y; lbl = "HB"; }
    else if (!strcmp(id, "nitro") || !strcmp(id, "boost")) { *btn = DM_BTN_A; lbl = "N2O"; }
    else if (!strcmp(id, "headlights")) { *btn = DM_BTN_B; lbl = "LGT"; }
    else if (!strcmp(id, "camera") || !strcmp(id, "camera_view")) { *btn = DM_BTN_R; lbl = "CAM"; }
    else if (!strcmp(id, "lookBack") || !strcmp(id, "look_back")) { *btn = DM_BTN_X; lbl = "BACK"; }
    else if (!strcmp(id, "musicSkip") || !strcmp(id, "next_track") || !strcmp(id, "music_skip")) { *btn = DM_BTN_L; lbl = "DJ"; }
    else if (!strcmp(id, "siren") || !strcmp(id, "horn")) { *btn = DM_BTN_LS; lbl = "SIR"; }
    else if (!strcmp(id, "emp") || !strcmp(id, "empWeapon")) { *btn = DM_BTN_LEFT; lbl = "EMP"; }
    else if (!strcmp(id, "spikes") || !strcmp(id, "spikeStrip")) { *btn = DM_BTN_DOWN; lbl = "SPK"; }
    else if (!strcmp(id, "heli") || !strcmp(id, "helicopter")) { *btn = DM_BTN_UP; lbl = "HELI"; }
    else if (!strcmp(id, "turbo")) { *btn = DM_BTN_UP; lbl = "TRB"; }
    else if (!strcmp(id, "roadblock")) { *btn = DM_BTN_RIGHT; lbl = "BLK"; }
    else if (!strcmp(id, "jammer")) { *btn = DM_BTN_RIGHT; lbl = "JAM"; }
#endif
    else if (!strcmp(id, "pause") || !strcmp(id, "game_pause") || !strcmp(id, "pauseMenu") || !strcmp(id, "btnPlus") || !strcmp(id, "nav_pause")) { *btn = DM_BTN_PLUS; lbl = "+"; }
    else if (!strcmp(id, "btnMinus") || !strcmp(id, "layers") || !strcmp(id, "car_specs")) { *btn = DM_BTN_MINUS; lbl = "-"; }
    else if (!strcmp(id, "btnZL") || !strcmp(id, "rotate_left") || !strcmp(id, "rotLeft")) { *btn = DM_BTN_ZL; lbl = "ZL"; }
    else if (!strcmp(id, "btnZR") || !strcmp(id, "rotate_right") || !strcmp(id, "rotRight")) { *btn = DM_BTN_ZR; lbl = "ZR"; }
    else if (!strcmp(id, "dpadUp") || !strcmp(id, "nav_up") || !strcmp(id, "navUp")) { *btn = DM_BTN_UP; lbl = "^"; }
    else if (!strcmp(id, "dpadDown") || !strcmp(id, "nav_down") || !strcmp(id, "navDown")) { *btn = DM_BTN_DOWN; lbl = "v"; }
    else if (!strcmp(id, "dpadLeft") || !strcmp(id, "nav_left") || !strcmp(id, "navLeft")) { *btn = DM_BTN_LEFT; lbl = "<"; }
    else if (!strcmp(id, "dpadRight") || !strcmp(id, "nav_right") || !strcmp(id, "navRight")) { *btn = DM_BTN_RIGHT; lbl = ">"; }
    else if (!strcmp(id, "actA") || !strcmp(id, "btnA") || !strcmp(id, "nav_select") || !strcmp(id, "confirm") || !strcmp(id, "actSelect") || !strcmp(id, "freedrive")) { *btn = DM_BTN_A; lbl = "A"; }
    else if (!strcmp(id, "actB") || !strcmp(id, "btnB") || !strcmp(id, "nav_back") || !strcmp(id, "back") || !strcmp(id, "actBack")) { *btn = DM_BTN_B; lbl = "B"; }
    else if (!strcmp(id, "actX") || !strcmp(id, "btnX") || !strcmp(id, "wrap") || !strcmp(id, "photo_mode") || !strcmp(id, "actWheels") || !strcmp(id, "wheels")) { *btn = DM_BTN_X; lbl = "X"; }
    else if (!strcmp(id, "actY") || !strcmp(id, "btnY") || !strcmp(id, "paint") || !strcmp(id, "actPaint")) { *btn = DM_BTN_Y; lbl = "Y"; }
    else if (!strcmp(id, "btnL") || !strcmp(id, "nav_tab_prev") || !strcmp(id, "tab_prev") || !strcmp(id, "tabPrev")) { *btn = DM_BTN_L; lbl = "L"; }
    else if (!strcmp(id, "btnR") || !strcmp(id, "nav_tab_next") || !strcmp(id, "tab_next") || !strcmp(id, "tabNext")) { *btn = DM_BTN_R; lbl = "R"; }
    else if (!strcmp(id, "_layer")) { *kind = HUD_KIND_LAYER; }
    snprintf(out_label, lcap, "%s", lbl);
}

static void hud_add_btn(int layer, const char *id, const char *lbl, float x_pct, float y_pct, float w_dp, float h_dp, int racer) {
    if (layer < 0 || layer >= HUD_LAYER_COUNT || g_hud_counts[layer] >= HUD_MAX_BTNS) return;
    hud_btn_t *b = &g_hud_btns[layer][g_hud_counts[layer]++];
    memset(b, 0, sizeof *b);
    snprintf(b->id, sizeof b->id, "%s", id);
    hud_map_id(id, lbl, &b->kind, &b->btn, b->label, sizeof b->label);
    b->x = (x_pct <= 1.0f && y_pct <= 1.0f) ? x_pct : (x_pct / 100.0f);
    b->y = (x_pct <= 1.0f && y_pct <= 1.0f) ? y_pct : (y_pct / 100.0f);
    b->w = (w_dp > 8.0f ? w_dp : 56.0f) / 360.0f;
    b->h = (h_dp > 8.0f ? h_dp : 48.0f) / 360.0f;
    b->racer = racer;
}

static void hud_load_defaults(int layer) {
    g_hud_counts[layer] = 0;
    const char *ln = layer == HUD_LAYER_COP ? "COP" : layer == HUD_LAYER_RACER ? "RACER" : "MENU";
    hud_add_btn(layer, "_layer", ln, 50.0f, 5.5f, 76.0f, 28.0f, layer == HUD_LAYER_RACER);
    if (layer == HUD_LAYER_COP) {
        hud_add_btn(layer, "steerLeft", "<", 8, 78, 64, 54, 0);
        hud_add_btn(layer, "steerRight", ">", 18, 78, 64, 54, 0);
        hud_add_btn(layer, "emp", "EMP", 8, 44, 54, 46, 0);
        hud_add_btn(layer, "spikes", "SPK", 17, 44, 54, 46, 0);
        hud_add_btn(layer, "roadblock", "BLK", 8, 24, 54, 44, 0);
        hud_add_btn(layer, "heli", "HELI", 17, 24, 54, 44, 0);
        hud_add_btn(layer, "siren", "SIR", 68, 16, 50, 40, 0);
        hud_add_btn(layer, "pause", "II", 50, 16, 44, 38, 0);
        hud_add_btn(layer, "nitro", "N2O", 82, 46, 56, 48, 0);
        hud_add_btn(layer, "handbrake", "HB", 92, 46, 56, 48, 1);
        hud_add_btn(layer, "brake", "BRK", 80, 78, 62, 54, 1);
        hud_add_btn(layer, "gas", "GAS", 91, 76, 68, 62, 1);
    } else if (layer == HUD_LAYER_RACER) {
        hud_add_btn(layer, "steerLeft", "<", 8, 78, 64, 54, 0);
        hud_add_btn(layer, "steerRight", ">", 18, 78, 64, 54, 0);
        hud_add_btn(layer, "emp", "EMP", 8, 44, 54, 46, 0);
        hud_add_btn(layer, "spikes", "SPK", 17, 44, 54, 46, 0);
        hud_add_btn(layer, "jammer", "JAM", 8, 24, 54, 44, 1);
        hud_add_btn(layer, "turbo", "TRB", 17, 24, 54, 44, 1);
        hud_add_btn(layer, "pause", "II", 50, 16, 44, 38, 0);
        hud_add_btn(layer, "nitro", "N2O", 82, 46, 56, 48, 0);
        hud_add_btn(layer, "handbrake", "HB", 92, 46, 56, 48, 1);
        hud_add_btn(layer, "brake", "BRK", 80, 78, 62, 54, 1);
        hud_add_btn(layer, "gas", "GAS", 91, 76, 68, 62, 1);
    } else {
        hud_add_btn(layer, "dpadUp", "^", 14, 52, 54, 50, 0);
        hud_add_btn(layer, "dpadDown", "v", 14, 82, 54, 50, 0);
        hud_add_btn(layer, "dpadLeft", "<", 8, 67, 54, 50, 0);
        hud_add_btn(layer, "dpadRight", ">", 20, 67, 54, 50, 0);
        hud_add_btn(layer, "btnL", "L", 10, 18, 54, 46, 0);
        hud_add_btn(layer, "btnR", "R", 90, 18, 54, 46, 0);
        hud_add_btn(layer, "pause", "II", 50, 16, 46, 42, 0);
        hud_add_btn(layer, "btnY", "Y", 84, 48, 56, 52, 1);
        hud_add_btn(layer, "btnX", "X", 75, 65, 56, 52, 0);
        hud_add_btn(layer, "btnA", "A", 92, 65, 58, 54, 1);
        hud_add_btn(layer, "btnB", "B", 84, 82, 56, 52, 1);
    }
}

static const char *json_find_str(const char *s, const char *end, const char *key, char *out, size_t cap) {
    char pat[48]; snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p || p >= end) return NULL;
    p = strchr(p + strlen(pat), ':'); if (!p || p >= end) return NULL;
    p = strchr(p + 1, '"'); if (!p || p >= end) return NULL;
    p++;
    const char *q = strchr(p, '"'); if (!q || q >= end) return NULL;
    size_t n = (size_t)(q - p); if (n >= cap) n = cap - 1;
    memcpy(out, p, n); out[n] = 0;
    return q + 1;
}

static int json_find_num(const char *s, const char *end, const char *key, float *out) {
    char pat[48]; snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p || p >= end) return 0;
    p = strchr(p + strlen(pat), ':'); if (!p || p >= end) return 0;
    *out = strtof(p + 1, NULL);
    return 1;
}

static int json_find_bool(const char *s, const char *end, const char *key) {
    char pat[48]; snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p || p >= end) return 0;
    p = strchr(p + strlen(pat), ':'); if (!p || p >= end) return 0;
    while (p < end && (*p == ':' || *p == ' ' || *p == '\t')) p++;
    return p < end && *p == 't';
}

static void hud_parse_array(const char *buf, const char *key, int layer) {
    char pat[32]; snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return;
    p = strchr(p, '['); if (!p) return;
    const char *arr_end = strchr(p, ']'); if (!arr_end) return;
    g_hud_counts[layer] = 0;
    const char *ln = layer == HUD_LAYER_COP ? "COP" : layer == HUD_LAYER_RACER ? "RACER" : "MENU";
    hud_add_btn(layer, "_layer", ln, 50.0f, 5.5f, 76.0f, 28.0f, layer == HUD_LAYER_RACER);
    while (p < arr_end) {
        const char *obj = strchr(p, '{'); if (!obj || obj >= arr_end) break;
        const char *oend = strchr(obj, '}'); if (!oend || oend > arr_end) break;
        char id[24] = "", lbl[16] = "";
        float x = 50, y = 50, w = 54, h = 46;
        if (json_find_str(obj, oend, "id", id, sizeof id)) {
            json_find_str(obj, oend, "label", lbl, sizeof lbl);
            json_find_num(obj, oend, "x", &x);
            json_find_num(obj, oend, "y", &y);
            json_find_num(obj, oend, "w", &w);
            json_find_num(obj, oend, "h", &h);
            int racer = json_find_bool(obj, oend, "racer");
            hud_add_btn(layer, id, lbl, x, y, w, h, racer);
        }
        p = oend + 1;
    }
}

static void hud_load(void) {
    pthread_mutex_lock(&g_hud_mu);
    for (int l = 0; l < HUD_LAYER_COUNT; l++) hud_load_defaults(l);
    char paths[2][768];
    snprintf(paths[0], sizeof paths[0], "%s/launcher_ui.json", g_root);
#if DM_GAME_PROGRAM_ID == 0x0100DBF01000A000ULL
    snprintf(paths[1], sizeof paths[1], "/sdcard/Games/BPR/launcher_ui.json");
#else
    snprintf(paths[1], sizeof paths[1], "/sdcard/Games/NFSHPR/launcher_ui.json");
#endif
    FILE *f = NULL;
    for (int i = 0; i < 2 && !f; i++) f = fopen(paths[i], "rb");
    if (f) {
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz < 262144) {
            char *buf = malloc((size_t)sz + 1);
            if (buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz) {
                buf[sz] = 0;
                hud_parse_array(buf, "cop", HUD_LAYER_COP);
                hud_parse_array(buf, "racer", HUD_LAYER_RACER);
                hud_parse_array(buf, "menu", HUD_LAYER_MENU);
            }
            free(buf);
        }
        fclose(f);
    }
    for (int l = 0; l < HUD_LAYER_COUNT; l++) if (g_hud_counts[l] <= 1) hud_load_defaults(l);
    atomic_fetch_add(&g_hud_ver, 1);
    pthread_mutex_unlock(&g_hud_mu);
    LOG("[hud] loaded NFSHPR custom HUD (cop=%d, racer=%d, menu=%d)", g_hud_counts[0], g_hud_counts[1], g_hud_counts[2]);
}

int dm_hud_active(void) { return 1; }
int dm_hud_layer(void) {
    uint64_t hs = dm_nfshpr_hud_state();
    atomic_store_explicit(&g_hud_cached_hs, hs, memory_order_relaxed);
    int auto_l = dm_nfshpr_auto_layer();
    if (auto_l >= 0) {
        int prev = atomic_exchange(&g_hud_last_auto, auto_l);
        if (prev != auto_l) {
            int target = (auto_l == HUD_LAYER_MENU) ? HUD_LAYER_MENU
                       : (hs & DM_HUD_ST_COP) ? HUD_LAYER_COP
                       : (hs & DM_HUD_ST_RACER) ? HUD_LAYER_RACER
                       : atomic_load(&g_hud_drive_layer);
            if (target == HUD_LAYER_COP || target == HUD_LAYER_RACER)
                atomic_store(&g_hud_drive_layer, target);
            if (atomic_load(&g_hud_layer) != target) {
                atomic_store(&g_hud_layer, target);
                atomic_fetch_add(&g_hud_ver, 1);
                for (int i = 0; i < HUD_MAX_BTNS; i++) atomic_store(&g_hud_press_t[i], 0);
                LOG("[hud] auto-switched layer -> %d (auto=%d state=%#llx)",
                    target, auto_l, (unsigned long long)hs);
            }
        }
    }
    return atomic_load(&g_hud_layer);
}
int dm_hud_ver(void) { return atomic_load(&g_hud_ver); }
int dm_hud_count(void) { int l = dm_hud_layer(); return g_hud_counts[l]; }
const hud_btn_t *dm_hud_btns(void) { int l = dm_hud_layer(); return g_hud_btns[l]; }
static int hud_btn_visible(const hud_btn_t *b, int lay, uint64_t hs) {
    if (!b) return 0;
#if DM_GAME_PROGRAM_ID == 0x0100DBF01000A000ULL
    (void)lay; (void)hs;
    return 1;
#else
    const char *id = b->id;
    if (!(hs & DM_HUD_ST_READY)) return 1;
    int loaded = (hs & DM_HUD_ST_LOADED) != 0;
    int in_race = loaded && ((hs & DM_HUD_ST_PLAYER_OK) != 0);
    if (b->kind == HUD_KIND_LAYER || !strcmp(id, "_layer")) return 1;
    if (!strcmp(id, "pause") || !strcmp(id, "game_pause")) return 1;
    if (!strcmp(id, "heli") || !strcmp(id, "helicopter"))
        return in_race && (hs & DM_HUD_ST_WEAPONS_OK) && (hs & DM_HUD_W_HELI);
    if (!strcmp(id, "roadblock"))
        return in_race && (hs & DM_HUD_ST_WEAPONS_OK) && (hs & DM_HUD_W_ROADBLOCK);
    if (!strcmp(id, "turbo"))
        return in_race && (hs & DM_HUD_ST_WEAPONS_OK) && (hs & DM_HUD_W_TURBO);
    if (!strcmp(id, "jammer"))
        return in_race && (hs & DM_HUD_ST_WEAPONS_OK) && (hs & DM_HUD_W_JAMMER);
    if (!strcmp(id, "emp") || !strcmp(id, "empWeapon")) {
        if (!in_race || !(hs & DM_HUD_ST_WEAPONS_OK)) return 0;
        if (hs & DM_HUD_ST_COP) return (hs & DM_HUD_W_COP_EMP) != 0;
        if (hs & DM_HUD_ST_RACER) return (hs & DM_HUD_W_RACER_EMP) != 0;
        return (hs & (DM_HUD_W_COP_EMP | DM_HUD_W_RACER_EMP)) != 0;
    }
    if (!strcmp(id, "spikes") || !strcmp(id, "spikeStrip")) {
        if (!in_race || !(hs & DM_HUD_ST_WEAPONS_OK)) return 0;
        if (hs & DM_HUD_ST_COP) return (hs & DM_HUD_W_COP_SPK) != 0;
        if (hs & DM_HUD_ST_RACER) return (hs & DM_HUD_W_RACER_SPK) != 0;
        return (hs & (DM_HUD_W_COP_SPK | DM_HUD_W_RACER_SPK)) != 0;
    }
    if (!strcmp(id, "siren")) return in_race && (hs & DM_HUD_ST_COP);
    if (b->kind == HUD_KIND_STEER_L || b->kind == HUD_KIND_STEER_R ||
        (b->kind == HUD_KIND_STEER_STICK && lay != HUD_LAYER_MENU) ||
        !strcmp(id, "gas") || !strcmp(id, "brake") || !strcmp(id, "handbrake") || !strcmp(id, "nitro") ||
        !strcmp(id, "steerLeft") || !strcmp(id, "steerRight") || !strcmp(id, "steer_left") || !strcmp(id, "steer_right") ||
        !strcmp(id, "camera") || !strcmp(id, "camera_view") || !strcmp(id, "lookBack") || !strcmp(id, "look_back") ||
        !strcmp(id, "headlights") || !strcmp(id, "musicSkip") || !strcmp(id, "next_track") || !strcmp(id, "music_skip"))
        return in_race;
    return 1;
#endif
}
int dm_hud_visible(int idx) {
    int l = atomic_load_explicit(&g_hud_layer, memory_order_relaxed);
    if (idx < 0 || idx >= g_hud_counts[l]) return 0;
    return hud_btn_visible(&g_hud_btns[l][idx], l, atomic_load_explicit(&g_hud_cached_hs, memory_order_relaxed));
}
int64_t dm_hud_pressed(int idx) { return (idx >= 0 && idx < HUD_MAX_BTNS) ? atomic_load(&g_hud_press_t[idx]) : 0; }
void dm_hud_stick(float *dx, float *dy) { *dx = atomic_load(&g_hud_stick_x[0]) / 10000.0f; *dy = atomic_load(&g_hud_stick_y[0]) / 10000.0f; }
void dm_hud_stick_ex(int idx, float *dx, float *dy) {
    if (idx < 0 || idx > 1) { *dx = 0; *dy = 0; return; }
    *dx = atomic_load(&g_hud_stick_x[idx]) / 10000.0f;
    *dy = atomic_load(&g_hud_stick_y[idx]) / 10000.0f;
}

static _Atomic int g_tx_ver;   // the text entry's edit count: the panel is drawn again when it changes
static _Atomic int g_ed_st;    // the layout editor's state for dm_menu_state (overlay_layout.h OVE_ST)
static _Atomic int g_sp_on, g_sp_hi = -1, g_sp_ver;   // the save picker (below): open, its highlighted row, its edit count
static _Atomic int g_sv_st, g_sv_n;                   // Export save: its outcome (overlay_layout.h OVX_*), the exports made
int dm_menu_state(void) {
    if (atomic_load(&g_crash_state)) return OVC_ST | ((atomic_load(&g_menu_hi) + 1) << 4);
    if (atomic_load(&g_tx_on)) return 1 << 16 | (atomic_load(&g_tx_ver) & 0xffff);
    return -1;
}
int dm_overlay_fps(void) { return atomic_load(&g_set_fps) && !atomic_load(&g_menu); }   // gfx_vk_present.c draws the counter (not while the menu holds the game)
static void menu_open(int hi) {
    if (!atomic_load(&g_running) || atomic_exchange(&g_menu, 1)) return;
    atomic_store(&g_menu_hi, hi); g_menu_ptr = -1;
    if (atomic_load(&g_sv_st) != OVX_BUSY) atomic_store(&g_sv_st, OVX_IDLE);   // the last export's note goes (one still copying stays)
    dm_input_set(0, 0, 0, 0, 0); dm_touch_set(NULL, 0); g_touch_btn = 0;   // nothing stays pressed in the game
    for (int i = 0; i < 16; i++) atomic_store(&g_press_t[i], 0);
    for (int s = 0; s < 2; s++) { atomic_store(&g_stick_t[s], 0); for (int a = 0; a < 2; a++) atomic_store(&g_knob[s][a], 0); }
    if (g_pad_used) { g_btn = 0; memset(g_ax, 0, sizeof g_ax); pad_publish(); }
    for (int i = 0; i < 32; i++) g_ptr_ctl[i] = 0;
    dm_haptics_suspend(4, 1);   // (bits 1 and 2 are the iOS front end's reasons)
    hold_sync(); dm_overlay_redraw();
    LOG("[menu] opened: the game is paused");
}
static void ed_cancel(void); static void sp_back(void);
static void menu_close(void) {
    if (atomic_load(&g_edit)) { ed_cancel(); return; }   // the editor first: its changes are kept or thrown away before the game goes on
    if (atomic_load(&g_sp_on)) { sp_back(); return; }    // the save picker: back a step
    if (!atomic_exchange(&g_menu, 0)) return;
    g_menu_ptr = -1; atomic_store(&g_menu_t, 0);
    hold_sync(); dm_haptics_suspend(4, 0); dm_overlay_redraw();
    LOG("[menu] closed: the game goes on (gamepad %s, opacity %d%%, rumble %s, frame rate %s, %s)", atomic_load(&g_set_overlay) ? "on" : "off", atomic_load(&g_set_opacity),
        atomic_load(&g_set_rumble) ? "on" : "off", atomic_load(&g_set_fps) ? "shown" : "hidden", dm_opmode() ? "docked" : "handheld");
}
static void menu_opacity(int v) {   // the slider: a new value is drawn at once and saved when the finger lifts (menu_touch) or with each controller step
    v = v < OV_OPACITY_MIN ? OV_OPACITY_MIN : v > OV_OPACITY_MAX ? OV_OPACITY_MAX : v;
    if (atomic_exchange(&g_set_opacity, v) != v) { dm_overlay_redraw(); }
}
static void menu_tab(int t) { t = (t % OVM_TABS + OVM_TABS) % OVM_TABS; if (atomic_exchange(&g_menu_tab, t) != t) dm_haptics_android_tap(); dm_overlay_redraw(); }
static void start_game_host(void);
static void menu_fsr_sharp(int v) {
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    if (atomic_exchange(&g_set_fsr_sharp, v) != v) {
        char buf[16]; snprintf(buf, sizeof buf, "%.2f", v / 100.0f); setenv("DM_VK_FSR_SHARPNESS", buf, 1);
        dm_overlay_redraw();
    }
}
static void ed_open(void); static void sp_open(void); static void save_export(void);
static void menu_do(int item) {
    if (item == OVM_STEER) {
        int st = (atomic_load(&g_set_steer) + 1) % 3;
        atomic_store(&g_set_steer, st);
        settings_save();
    }
    else if (item == OVM_OVERLAY) { atomic_store(&g_set_overlay, !atomic_load(&g_set_overlay)); atomic_store(&g_overlay, 1); settings_save(); }
    else if (item == OVM_RUMBLE) { int on = !atomic_load(&g_set_rumble); atomic_store(&g_set_rumble, on); dm_haptics_android_set(on); settings_save(); }
    else if (item == OVM_FPS) { atomic_store(&g_set_fps, !atomic_load(&g_set_fps)); settings_save(); }
    else if (item == OVM_MODE) { dm_set_opmode(dm_opmode() ? 0 : 1); settings_save(); }
    else if (item == OVM_FSR) { int f = !atomic_load(&g_set_fsr); atomic_store(&g_set_fsr, f); setenv("DM_VK_FSR", f ? "1" : "0", 1); settings_save(); }
    else if (item == OVM_LAUNCHER_CFG) { dm_haptics_android_tap(); settings_save(); open_launcher_settings(g_act); return; }
    else if (item == OVM_COPY_LOG) { dm_copy_log_to_clipboard(); dm_overlay_redraw(); return; }
    else if (item == OVM_TAB) { menu_tab(atomic_load(&g_menu_tab) + 1); return; }
    else if (item == OVM_EDIT) { dm_haptics_android_tap(); ed_open(); return; }
    else if (item == OVM_OPACITY || item == OVM_FSR_SHARP) return;
    else if (item == OVM_EXPORT) { if (atomic_load(&g_sv_st) == OVX_BUSY) return; save_export(); }
    else if (item == OVM_IMPORT) { dm_haptics_android_tap(); sp_open(); return; }
    if (item >= 0 && item < OVM_N) dm_haptics_android_tap();
    if (item == OVM_RESUME) {
        if (atomic_load(&g_crash_state)) {
            atomic_store(&g_crash_state, 0);
            atomic_store(&g_launcher_active, 1);
            dm_overlay_redraw();
        } else {
            menu_close();
        }
    } else dm_overlay_redraw();
}
static int scan_and_setup_romfs(ANativeActivity *act, int sdk);
static void menu_touch(AInputEvent *e, float W, float H) {   // a press on a row does it when it lifts there; a tap outside the panel or on the menu button closes
    int act = AMotionEvent_getAction(e) & AMOTION_EVENT_ACTION_MASK, ai = AMotionEvent_getAction(e) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    int i = act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_UP ? 0 : ai, id = AMotionEvent_getPointerId(e, (size_t)i) & 31;
    float x = AMotionEvent_getX(e, (size_t)i), y = AMotionEvent_getY(e, (size_t)i), p[4]; ov_menu_rect(W, H, p);
    int c = ctl_at(x, y, W, H), row = c >= 0 && OV_CTLS[c].kind == OV_MENU ? -3 : ov_menu_row_at(x, y, W, H), tab = atomic_load(&g_menu_tab);
    int item = row >= 0 ? ov_menu_item(tab, row) : -1;
    if (act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        if (g_menu_ptr >= 0) return;
        g_menu_ptr = id; g_menu_row = row;
        if (atomic_load(&g_launcher_active)) {
            if (row >= 0) { atomic_store(&g_menu_hi, row); dm_overlay_redraw(); }
            return;
        }
        if (item == OVM_TAB) menu_tab(ov_menu_tab_at(x, p));   // a tab opens as the finger touches it
        else if (item == OVM_OPACITY) menu_opacity(ov_menu_track_value(x, p, row));
        else if (item == OVM_FSR_SHARP) menu_fsr_sharp(ov_menu_sharp_value(x, p, row));
        if (row >= 0) { atomic_store(&g_menu_hi, item >= 0 ? row : -1); dm_overlay_redraw(); }
    } else if (act == AMOTION_EVENT_ACTION_MOVE && g_menu_ptr >= 0 && g_menu_row >= 0) {
        if (atomic_load(&g_launcher_active)) {
            float kx = AMotionEvent_getX(e, 0), ky = AMotionEvent_getY(e, 0);
            int r = ov_menu_row_at(kx, ky, W, H);
            if (atomic_exchange(&g_menu_hi, r) != r) dm_overlay_redraw();
            return;
        }
        for (size_t k = 0; k < AMotionEvent_getPointerCount(e); k++) if ((AMotionEvent_getPointerId(e, k) & 31) == g_menu_ptr) {
            float kx = AMotionEvent_getX(e, k), ky = AMotionEvent_getY(e, k);
            if (ov_menu_item(tab, g_menu_row) == OVM_OPACITY) { menu_opacity(ov_menu_track_value(kx, p, g_menu_row)); continue; }
            if (ov_menu_item(tab, g_menu_row) == OVM_FSR_SHARP) { menu_fsr_sharp(ov_menu_sharp_value(kx, p, g_menu_row)); continue; }
            int r = ov_menu_row_at(kx, ky, W, H), hi = r == g_menu_row && ov_menu_item(tab, r) >= 0 ? r : -1;
            if (atomic_exchange(&g_menu_hi, hi) != hi) dm_overlay_redraw();
        }
    } else if ((act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_POINTER_UP) && id == g_menu_ptr) {
        int down = g_menu_row; g_menu_ptr = -1; atomic_store(&g_menu_hi, -1);
        if (atomic_load(&g_crash_state)) {
            if (row == down) {
                if (row == 3) { dm_copy_log_to_clipboard(); dm_overlay_redraw(); }
                else if (row == 5) { atomic_store(&g_crash_state, 0); atomic_store(&g_launcher_active, 1); dm_overlay_redraw(); }
                else if (row == 6) { _exit(0); }
            }
            return;
        }
        if (atomic_load(&g_launcher_active)) {
            if (row == down && row >= 0) {
                dm_haptics_android_tap();
                if (row == 1) { // RomFS status tap -> re-scan
                    scan_and_setup_romfs(g_act, 33);
                    dm_overlay_redraw();
                } else if (row == 2) { // Resolution 720p / 1080p
                    dm_set_opmode(dm_opmode() ? 0 : 1);
                    settings_save();
                    dm_overlay_redraw();
                } else if (row == 3) { // FSR 1.0 toggle
                    int f = !atomic_load(&g_set_fsr);
                    atomic_store(&g_set_fsr, f);
                    setenv("DM_VK_FSR", f ? "1" : "0", 1);
                    settings_save();
                    dm_overlay_redraw();
                } else if (row == 4) { // Steer mode toggle
                    int st = (atomic_load(&g_set_steer) + 1) % 3;
                    atomic_store(&g_set_steer, st);
                    settings_save();
                    dm_overlay_redraw();
                } else if (row == 5) { // Main Action: Start Race or Re-scan
                    if (atomic_load(&g_romfs_ok)) {
                        atomic_store(&g_launcher_active, 0);
                        start_game_host();
                    } else {
                        scan_and_setup_romfs(g_act, 33);
                        dm_overlay_redraw();
                    }
                } else if (row == 6) { // Copy log / Exit
                    dm_copy_log_to_clipboard();
                    dm_overlay_redraw();
                }
            }
            return;
        }
        if (down >= 0 && ov_menu_item(tab, down) == OVM_OPACITY) { settings_save(); dm_overlay_redraw(); }
        else if (down >= 0 && ov_menu_item(tab, down) == OVM_FSR_SHARP) { settings_save(); dm_overlay_redraw(); }
        else if (row == down && item >= 0 && item != OVM_TAB) menu_do(item);
        else if (row == down && (row == -2 || row == -3)) {
            if (!atomic_load(&g_launcher_active) && !atomic_load(&g_crash_state)) {
                dm_haptics_android_tap(); menu_close();
            }
        }
        else dm_overlay_redraw();
    } else if (act == AMOTION_EVENT_ACTION_CANCEL) { g_menu_ptr = -1; atomic_store(&g_menu_hi, -1); dm_overlay_redraw(); }
}
static void ed_key(uint64_t bit); static void sp_key(uint64_t bit);
static void menu_key(uint64_t bit) {   // a controller key pressed while the menu is open: up and down go through the rows, left and right change the tab or the
    if (atomic_load(&g_edit)) { ed_key(bit); return; }   // opacity on their rows, L and R change the tab anywhere, A does the row, B and + close
    if (atomic_load(&g_sp_on)) { sp_key(bit); return; }
    int hi = atomic_load(&g_menu_hi), tab = atomic_load(&g_menu_tab), item = hi >= 0 ? ov_menu_item(tab, hi) : -1;
    if (bit == DM_BTN_UP || bit == DM_BTN_DOWN) {
        for (int k = 0; k < OVM_ROWS; k++) { hi = hi < 0 ? (bit == DM_BTN_UP ? OVM_ROWS - 1 : 1) : (hi + (bit == DM_BTN_UP ? OVM_ROWS - 1 : 1)) % OVM_ROWS; if (ov_menu_item(tab, hi) >= 0) break; }
        atomic_store(&g_menu_hi, hi); dm_overlay_redraw();
    } else if ((bit == DM_BTN_LEFT || bit == DM_BTN_RIGHT) && item == OVM_OPACITY) { menu_opacity(atomic_load(&g_set_opacity) + (bit == DM_BTN_LEFT ? -5 : 5)); settings_save(); }
    else if ((bit == DM_BTN_LEFT || bit == DM_BTN_RIGHT) && item == OVM_TAB) menu_tab(tab + (bit == DM_BTN_LEFT ? -1 : 1));
    else if (bit == DM_BTN_L || bit == DM_BTN_ZL || bit == DM_BTN_R || bit == DM_BTN_ZR) {
        menu_tab(tab + (bit == DM_BTN_L || bit == DM_BTN_ZL ? -1 : 1));
        if (hi > 0 && ov_menu_item(atomic_load(&g_menu_tab), hi) < 0) atomic_store(&g_menu_hi, OVM_ROWS - 1);   // (the other tab has fewer rows)
    }
    else if (bit == DM_BTN_A) menu_do(hi < 0 ? OVM_RESUME : item);
    else if (bit == DM_BTN_B || bit == DM_BTN_PLUS) {
        if (!atomic_load(&g_launcher_active) && !atomic_load(&g_crash_state)) menu_close();
    }
}

// ---- the save manager (saves_android.c): Export save copies the game's committed save to the files folder's saves/ on a thread of its own (the row shows it
// copying, then the export's name); Import save opens the picker, in the menu's panel (overlay_layout.h OVS_*): the saves there newest first, a page of
// OVM_ROWS - 2 (left and right, L and R page), Back. A save chosen asks first; the import then waits for the next start (the save is not touched while the
// game runs) and the app ends, as the panel says. A controller: up and down choose, A does, B goes back; a finger taps a row, or outside the panel to go back ----
#define SP_MAX 64
#define SP_PER (OVM_ROWS - 2)
static pthread_mutex_t g_sp_mu = PTHREAD_MUTEX_INITIALIZER;   // the picker's list and the export's note
static struct { int n, page, confirm, closing, ptr, row; dm_save_entry e[SP_MAX], pick; } g_sp = {.ptr = -1};
static char g_sv_note[96];
int dm_save_note(char *out, int cap) { pthread_mutex_lock(&g_sp_mu); snprintf(out, (size_t)cap, "%s", g_sv_note); pthread_mutex_unlock(&g_sp_mu); return atomic_load(&g_sv_st); }
static void *export_run(void *a) {
    (void)a; char name[64], err[600]; int r = dm_saves_export("", name, sizeof name, err, sizeof err);
    pthread_mutex_lock(&g_sp_mu); snprintf(g_sv_note, sizeof g_sv_note, "%s", r ? err : name); pthread_mutex_unlock(&g_sp_mu);
    atomic_store(&g_sv_st, !r ? OVX_DONE : r == -ENOENT ? OVX_NOSAVE : OVX_FAILED); atomic_fetch_add(&g_sv_n, 1); dm_overlay_redraw();
    return NULL;
}
static void save_export(void) {
    pthread_t t; atomic_store(&g_sv_st, OVX_BUSY); dm_overlay_redraw();
    if (pthread_create(&t, NULL, export_run, NULL)) { atomic_store(&g_sv_st, OVX_FAILED); LOG("[RED] [saves] cannot start the export"); } else pthread_detach(t);
}
static void sp_changed(void) { atomic_fetch_add(&g_sp_ver, 1); dm_overlay_redraw(); }
static int sp_on_page(void) { int k = g_sp.n - g_sp.page * SP_PER; return k < 0 ? 0 : k > SP_PER ? SP_PER : k; }   // the caller holds g_sp_mu
static int sp_selectable(int row) {   // the rows a controller and a finger can choose
    pthread_mutex_lock(&g_sp_mu);
    int ok = g_sp.closing ? 0 : g_sp.confirm ? row == OVM_ROWS - 2 || row == OVM_ROWS - 1 : (row >= 1 && row <= sp_on_page()) || row == OVM_ROWS - 1;
    pthread_mutex_unlock(&g_sp_mu); return ok;
}
static void sp_open(void) {
    pthread_mutex_lock(&g_sp_mu);
    int n = g_sp.n = dm_saves_list(g_sp.e, SP_MAX); g_sp.page = g_sp.confirm = g_sp.closing = 0; g_sp.ptr = -1;
    pthread_mutex_unlock(&g_sp_mu);
    atomic_store(&g_sp_hi, n ? 1 : OVM_ROWS - 1); atomic_store(&g_sp_on, 1); sp_changed();
    LOG("[saves] picker opened: %d saves in %s", n, dm_saves_dir());
}
static void sp_back(void) {   // the confirmation → the list → the menu (nothing once the import is under way)
    pthread_mutex_lock(&g_sp_mu); int closing = g_sp.closing, confirm = g_sp.confirm; if (!closing) g_sp.confirm = 0; g_sp.ptr = -1; pthread_mutex_unlock(&g_sp_mu);
    if (closing) return;
    dm_haptics_android_tap();
    if (confirm) { atomic_store(&g_sp_hi, 1); sp_changed(); return; }
    atomic_store(&g_sp_on, 0); atomic_store(&g_menu_hi, -1); dm_overlay_redraw();
}
static void *sp_end(void *a) {   // the panel's note shows for a moment, then the app ends; the next start imports the save (saves_android.c dm_saves_start)
    (void)a; sleep(3); LOG("[saves] the app ends for the import"); _exit(0);
}
static void sp_do(int row) {
    if (!sp_selectable(row)) return;
    dm_haptics_android_tap();
    if (row == OVM_ROWS - 1) { sp_back(); return; }
    pthread_mutex_lock(&g_sp_mu);
    if (!g_sp.confirm) { g_sp.pick = g_sp.e[g_sp.page * SP_PER + row - 1]; g_sp.confirm = 1; pthread_mutex_unlock(&g_sp_mu); atomic_store(&g_sp_hi, OVM_ROWS - 2); sp_changed(); return; }
    char name[64]; snprintf(name, sizeof name, "%s", g_sp.pick.name);
    pthread_mutex_unlock(&g_sp_mu);
    if (dm_saves_request_import(name)) return;
    pthread_mutex_lock(&g_sp_mu); g_sp.closing = 1; pthread_mutex_unlock(&g_sp_mu);
    atomic_store(&g_sp_hi, -1); sp_changed();
    pthread_t t; if (pthread_create(&t, NULL, sp_end, NULL)) sp_end(NULL); else pthread_detach(t);
}
static void sp_page(int d) {
    pthread_mutex_lock(&g_sp_mu); int pages = (g_sp.n + SP_PER - 1) / SP_PER, p = g_sp.page + d, ok = !g_sp.confirm && !g_sp.closing && p >= 0 && p < pages;
    if (ok) g_sp.page = p;
    int k = sp_on_page(); pthread_mutex_unlock(&g_sp_mu);
    if (!ok) return;
    int hi = atomic_load(&g_sp_hi); if (hi >= 1 && hi < OVM_ROWS - 1 && hi > k) atomic_store(&g_sp_hi, k);
    dm_haptics_android_tap(); sp_changed();
}
static void sp_key(uint64_t bit) {
    int hi = atomic_load(&g_sp_hi);
    if (bit == DM_BTN_UP || bit == DM_BTN_DOWN) {
        for (int k = 0; k < OVM_ROWS; k++) { hi = hi < 0 ? (bit == DM_BTN_UP ? OVM_ROWS - 1 : 0) : (hi + (bit == DM_BTN_UP ? OVM_ROWS - 1 : 1)) % OVM_ROWS; if (sp_selectable(hi)) break; }
        if (sp_selectable(hi)) { atomic_store(&g_sp_hi, hi); sp_changed(); }
    } else if (bit == DM_BTN_LEFT || bit == DM_BTN_L || bit == DM_BTN_ZL) sp_page(-1);
    else if (bit == DM_BTN_RIGHT || bit == DM_BTN_R || bit == DM_BTN_ZR) sp_page(1);
    else if (bit == DM_BTN_A) sp_do(hi);
    else if (bit == DM_BTN_B) sp_back();
}
static void sp_touch(AInputEvent *e, float W, float H) {   // a row is done when the finger that went down on it lifts there; outside the panel goes back
    int act = AMotionEvent_getAction(e) & AMOTION_EVENT_ACTION_MASK, ai = AMotionEvent_getAction(e) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    int i = act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_UP ? 0 : ai, id = AMotionEvent_getPointerId(e, (size_t)i) & 31;
    int row = ov_menu_row_at(AMotionEvent_getX(e, (size_t)i), AMotionEvent_getY(e, (size_t)i), W, H);
    if (act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        if (g_sp.ptr >= 0) return;
        g_sp.ptr = id; g_sp.row = row;
        if (sp_selectable(row)) { atomic_store(&g_sp_hi, row); sp_changed(); }
    } else if ((act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_POINTER_UP) && id == g_sp.ptr) {
        int down = g_sp.row; g_sp.ptr = -1;
        if (row == down && row == -2) sp_back(); else if (row == down) sp_do(row);
    } else if (act == AMOTION_EVENT_ACTION_CANCEL) g_sp.ptr = -1;
}
static void sp_size(char *out, int cap, const dm_save_entry *s) {
    if (s->bytes >= 1 << 20) snprintf(out, (size_t)cap, "%ld file%s, %.1f MB", s->files, s->files == 1 ? "" : "s", s->bytes / 1048576.0);
    else snprintf(out, (size_t)cap, "%ld file%s, %lld KB", s->files, s->files == 1 ? "" : "s", (s->bytes + 1023) / 1024);
}
#define SP_ROW(i, st, ...) do { rows[i].style = st; snprintf(rows[i].left, sizeof rows[i].left, __VA_ARGS__); } while (0)
int dm_save_rows(ov_srow rows[OVM_ROWS]) {   // (gfx_vk_present.c ov_save_panel)
    if (!atomic_load(&g_sp_on)) return 0;
    memset(rows, 0, sizeof(ov_srow) * OVM_ROWS);
    pthread_mutex_lock(&g_sp_mu);
    if (g_sp.closing) {
        SP_ROW(0, OVS_TITLE, "Importing the save"); SP_ROW(1, OVS_ITEM, "%s", g_sp.pick.name); sp_size(rows[1].right, sizeof rows[1].right, &g_sp.pick);
        SP_ROW(2, OVS_NOTE, "The game closes now. Open it again:"); SP_ROW(3, OVS_NOTE, "the save is imported as it starts.");
    } else if (g_sp.confirm) {
        SP_ROW(0, OVS_TITLE, "Import this save?"); SP_ROW(1, OVS_ITEM, "%s", g_sp.pick.name); sp_size(rows[1].right, sizeof rows[1].right, &g_sp.pick);
        SP_ROW(2, OVS_NOTE, "Your current save is exported first,"); SP_ROW(3, OVS_NOTE, "then the game closes: open it again.");
        SP_ROW(OVM_ROWS - 2, OVS_BUTTON, "Import and close"); SP_ROW(OVM_ROWS - 1, OVS_BACK, "Cancel");
    } else {
        int pages = (g_sp.n + SP_PER - 1) / SP_PER, k = sp_on_page();
        SP_ROW(0, OVS_TITLE, "Import a save"); if (pages > 1) snprintf(rows[0].right, sizeof rows[0].right, "page %d of %d", g_sp.page + 1, pages);
        for (int j = 0; j < k; j++) { const dm_save_entry *s = &g_sp.e[g_sp.page * SP_PER + j]; SP_ROW(1 + j, OVS_ITEM, "%s", s->name); sp_size(rows[1 + j].right, sizeof rows[1 + j].right, s); }
        if (!g_sp.n) {
            const char *d = strstr(dm_saves_dir(), "Android/data/");
            SP_ROW(1, OVS_NOTE, "No saves yet. Export one, or put a save folder"); SP_ROW(2, OVS_NOTE, "(a console's, as its save tools copy it) in");
            SP_ROW(3, OVS_NOTE, "%s", d ? d : dm_saves_dir());
        }
        SP_ROW(OVM_ROWS - 1, OVS_BACK, "Back");
    }
    pthread_mutex_unlock(&g_sp_mu);
    return 1;
}

// ---- the layout editor (overlay_layout.h OVE_*): opened from the menu, the game stays held. A finger on a control chooses it and drags it; a second finger
// pinches it bigger or smaller; - and + resize the chosen control, or every control when none is chosen; Reset puts the layout's places and sizes back;
// Save keeps the editor's layout (settings.txt, the next start too) and Cancel throws it away, asking first when something changed. Either goes back to the
// menu. A controller: + saves, B cancels; in the prompt A throws away and B goes back to editing. It edits the layout in use (tablet or phone) ----
static struct { int ptr, ptr2, sel, held, prompt, dirty, bdown, bar; float gx, gy, d0, s0; } g_ed = {-1, -1, -1, -1};   // bar: ptr went down on the toolbar or prompt
static void ed_publish(void) { atomic_store(&g_ed_st, g_ed.prompt | g_ed.dirty << 1 | (atomic_load(&g_set_grid) ? OVE_GRID_ON : 0) | (g_ed.held + 1) << 4 | (g_ed.sel + 1) << 8); dm_overlay_redraw(); }
static void ed_open(void) {
    for (int l = 0; l < 2; l++) for (int i = 0; i < OV_N; i++) for (int k = 0; k < 3; k++) atomic_store(&g_cust[1][l][i][k], atomic_load(&g_cust[0][l][i][k]));
    g_ed.ptr = g_ed.ptr2 = g_ed.sel = g_ed.held = g_ed.bdown = -1; g_ed.prompt = g_ed.dirty = g_ed.bar = 0; g_menu_ptr = -1;
    atomic_store(&g_edit, 1); atomic_fetch_add(&g_cust_ver, 1); ed_publish();
    LOG("[overlay] layout editor opened (%s layout)", LAYOUT_NAMES[dm_overlay_layout()]);
}
static void ed_close(int save) {
    if (save) for (int l = 0; l < 2; l++) for (int i = 0; i < OV_N; i++) for (int k = 0; k < 3; k++) atomic_store(&g_cust[0][l][i][k], atomic_load(&g_cust[1][l][i][k]));
    atomic_store(&g_edit, 0); atomic_fetch_add(&g_cust_ver, 1); g_menu_ptr = -1; atomic_store(&g_menu_hi, -1);
    if (save) settings_save();
    dm_haptics_android_tap(); dm_overlay_redraw();
    LOG("[overlay] layout editor closed: %s", save ? "the layout is saved" : g_ed.dirty ? "the changes are thrown away" : "no changes");
}
static void ed_cancel(void) { if (g_ed.dirty && !g_ed.prompt) { g_ed.prompt = 1; g_ed.held = -1; dm_haptics_android_tap(); ed_publish(); } else if (!g_ed.prompt) ed_close(0); }
static float ed_size(int l, int i) { int z = atomic_load(&g_cust[1][l][i][2]); return z ? z / 1000.0f : 1; }
static void ed_resize(int l, int i, float s) { s = fminf(fmaxf(s, OVE_SCALE_MIN), OVE_SCALE_MAX); atomic_store(&g_cust[1][l][i][2], (int)lroundf(s * 1000)); g_ed.dirty = 1; }
static void ed_do(int b) {
    int l = dm_overlay_layout();
    if (b == OVE_SMALLER || b == OVE_BIGGER) { float f = b == OVE_BIGGER ? 1.1f : 1 / 1.1f; for (int i = 0; i < OV_N; i++) if (g_ed.sel < 0 || i == g_ed.sel) ed_resize(l, i, ed_size(l, i) * f);
        atomic_fetch_add(&g_cust_ver, 1); }
    else if (b == OVE_RESET) { for (int i = 0; i < OV_N; i++) for (int k = 0; k < 3; k++) atomic_store(&g_cust[1][l][i][k], 0); g_ed.sel = -1; g_ed.dirty = 1; atomic_fetch_add(&g_cust_ver, 1); }
    else if (b == OVE_GRID) { atomic_store(&g_set_grid, !atomic_load(&g_set_grid)); settings_save(); }   // a setting, saved now: Cancel does not undo it
    else if (b == OVE_CANCEL) { ed_cancel(); return; }
    else if (b == OVE_SAVE) { ed_close(1); return; }
    else if (b == OVE_DISCARD) { ed_close(0); return; }
    else if (b == OVE_KEEP) g_ed.prompt = 0;
    dm_haptics_android_tap(); ed_publish();
}
static void ed_key(uint64_t bit) {
    if (g_ed.prompt) { if (bit == DM_BTN_A) ed_do(OVE_DISCARD); else if (bit == DM_BTN_B) ed_do(OVE_KEEP); return; }
    if (bit == DM_BTN_PLUS) ed_do(OVE_SAVE); else if (bit == DM_BTN_B) ed_do(OVE_CANCEL);
}
static void ed_drag(float x, float y, float W, float H) {   // the chosen control's centre follows the finger, kept on the screen
    int l = dm_overlay_layout(); float b[4]; ov_box(&OV_LAYOUTS[l][g_ed.sel], W, H, b);
    float step = atomic_load(&g_set_grid) ? H / OVE_GRID_ROWS : 0;
    float px = ov_drag_pos(x + g_ed.gx, b[2], W, step), py = ov_drag_pos(y + g_ed.gy, b[3], H, step);
    cust_place(1, l, g_ed.sel, px / W, py / H); g_ed.dirty = 1;
}
static void ed_touch(AInputEvent *e, float W, float H) {   // the prompt's buttons, else the toolbar's, else the controls
    int act = AMotionEvent_getAction(e) & AMOTION_EVENT_ACTION_MASK, ai = AMotionEvent_getAction(e) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    int i = act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_UP ? 0 : ai, id = AMotionEvent_getPointerId(e, (size_t)i) & 31, l = dm_overlay_layout();
    float x = AMotionEvent_getX(e, (size_t)i), y = AMotionEvent_getY(e, (size_t)i), tb[4], pr[4]; ov_ed_rect(W, H, tb); ov_ed_prompt_rect(W, H, pr);
    int at = g_ed.prompt ? ov_ed_button_at(x, y, pr, OVE_DISCARD, 2) : ov_ed_button_at(x, y, tb, 0, OVE_N);   // a button under the finger
    int on_bar = !g_ed.prompt && x >= tb[0] && x < tb[0] + tb[2] && y >= tb[1] && y < tb[1] + tb[3];
    if (act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        if (g_ed.prompt || on_bar) {   // a button: done when the finger lifts on it
            if (g_ed.ptr < 0) { g_ed.bdown = at; g_ed.ptr = id; g_ed.held = at; g_ed.bar = 1; ed_publish(); }   // (the chosen control stays chosen for - and +)
            return;
        }
        if (g_ed.ptr >= 0 && !g_ed.bar && g_ed.sel >= 0 && g_ed.ptr2 < 0) {   // a second finger: the pinch, from the two fingers' distance now
            for (size_t k = 0; k < AMotionEvent_getPointerCount(e); k++) if ((AMotionEvent_getPointerId(e, k) & 31) == g_ed.ptr)
                g_ed.d0 = hypotf(x - AMotionEvent_getX(e, k), y - AMotionEvent_getY(e, k));
            g_ed.ptr2 = id; g_ed.s0 = ed_size(l, g_ed.sel); return;
        }
        if (g_ed.ptr >= 0) return;
        int c = ctl_at(x, y, W, H); g_ed.sel = c; g_ed.ptr = c >= 0 ? id : -1; g_ed.bdown = -1; g_ed.bar = 0;   // a control is chosen (nothing: none is)
        if (c >= 0) { float b[4]; ov_box(&OV_LAYOUTS[l][c], W, H, b); g_ed.gx = b[0] - x; g_ed.gy = b[1] - y; dm_haptics_android_tap(); }
        ed_publish();
    } else if (act == AMOTION_EVENT_ACTION_MOVE) {
        float px[2] = {0, 0}, py[2] = {0, 0}; int got = 0;
        for (size_t k = 0; k < AMotionEvent_getPointerCount(e); k++) {
            int pid = AMotionEvent_getPointerId(e, k) & 31, w = pid == g_ed.ptr ? 0 : pid == g_ed.ptr2 ? 1 : -1; if (w < 0) continue;
            px[w] = AMotionEvent_getX(e, k); py[w] = AMotionEvent_getY(e, k); got |= 1 << w;
        }
        if (g_ed.ptr >= 0 && g_ed.bar) {   // on a button: it stays lit while the finger is on it
            if (got & 1) { int a = g_ed.prompt ? ov_ed_button_at(px[0], py[0], pr, OVE_DISCARD, 2) : ov_ed_button_at(px[0], py[0], tb, 0, OVE_N), h = a == g_ed.bdown ? a : -1;
                if (h != g_ed.held) { g_ed.held = h; ed_publish(); } }
            return;
        }
        if (g_ed.sel < 0 || g_ed.ptr < 0) return;
        if (g_ed.ptr2 >= 0 && got == 3 && g_ed.d0 > 1) ed_resize(l, g_ed.sel, g_ed.s0 * hypotf(px[0] - px[1], py[0] - py[1]) / g_ed.d0);
        else if (got & 1) ed_drag(px[0], py[0], W, H);
        else return;
        ed_publish();
    } else if (act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_POINTER_UP || act == AMOTION_EVENT_ACTION_CANCEL) {
        if (id == g_ed.ptr2 && act != AMOTION_EVENT_ACTION_CANCEL) { g_ed.ptr2 = -1; atomic_fetch_add(&g_cust_ver, 1); return; }
        if (id != g_ed.ptr && act != AMOTION_EVENT_ACTION_CANCEL) return;
        int b = g_ed.bar ? g_ed.bdown : -1; if (!g_ed.bar) atomic_fetch_add(&g_cust_ver, 1);
        g_ed.ptr = g_ed.ptr2 = g_ed.bdown = g_ed.held = -1; g_ed.bar = 0;
        if (b >= 0 && b == at && act != AMOTION_EVENT_ACTION_CANCEL) ed_do(b); else ed_publish();
    }
}

// ---- text entry: the game's software keyboard (nn::swkbd, hle_swkbd.c → front_text_input), as an on-screen keyboard of the overlay ----
// The game thread that asks waits here while the player types; the game is held as by the menu and the last frame is shown with the entry's panel and keys
// (overlay_layout.h ov_kb_*, drawn by gfx_vk_present.c ov_text_panel from dm_text_entry). Touch: tap the keys. Controller: the d-pad moves the highlight,
// A presses it, B erases, + accepts, − cancels. A physical keyboard types (letters, digits, space, punctuation as ASCII, the overlay's font), Del erases,
// Enter accepts. Back cancels (the game keeps its initial text). Android's own keyboard is not used: a code-less NativeActivity's content view is no text
// editor, so the system does not show one for it, and asking for one routed the key events to it
static pthread_mutex_t g_tx_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_tx_cv = PTHREAD_COND_INITIALIZER;
static struct { char title[128], text[256]; int n, max, done, ok, sel, shift, ptr; } g_tx;
int dm_text_entry(char *title, int tcap, char *text, int xcap, int *sel, int *shift) {   // the panel's content (the present thread); 0 when no entry is open
    if (!atomic_load(&g_tx_on)) return 0;
    pthread_mutex_lock(&g_tx_mu);
    snprintf(title, (size_t)tcap, "%s", g_tx.title); snprintf(text, (size_t)xcap, "%s", g_tx.text); *sel = g_tx.sel; *shift = g_tx.shift;
    pthread_mutex_unlock(&g_tx_mu);
    return 1;
}
static void tx_changed(void) { atomic_fetch_add(&g_tx_ver, 1); dm_overlay_redraw(); }
static void tx_add(int c) {   // the caller holds g_tx_mu; a capital ends the shift, as on a phone
    if (!c || g_tx.n >= g_tx.max) return;
    g_tx.text[g_tx.n++] = (char)c; g_tx.text[g_tx.n] = 0;
    if (c >= 'A' && c <= 'Z') g_tx.shift = 0;
}
static void tx_finish(int ok);
static void tx_press(int i) {   // an on-screen key
    if (i == OVK_OK) { tx_finish(1); return; }
    pthread_mutex_lock(&g_tx_mu);
    if (i == OVK_SHIFT) g_tx.shift = !g_tx.shift;
    else if (i == OVK_SPACE) tx_add(' ');
    else if (i == OVK_DEL) { if (g_tx.n) g_tx.text[--g_tx.n] = 0; }
    else tx_add(ov_kb_char(i, g_tx.shift));
    pthread_mutex_unlock(&g_tx_mu);
    dm_haptics_android_tap(); tx_changed();
}
static int tx_char(int32_t k, int32_t meta) {   // the ASCII character of a key, 0 for none
    int sh = (meta & AMETA_SHIFT_ON) != 0;
    if (k >= AKEYCODE_A && k <= AKEYCODE_Z) return (sh ^ ((meta & AMETA_CAPS_LOCK_ON) != 0) ? 'A' : 'a') + (k - AKEYCODE_A);
    if (k >= AKEYCODE_0 && k <= AKEYCODE_9) return sh ? ")!@#$%^&*("[k - AKEYCODE_0] : '0' + (k - AKEYCODE_0);
    switch (k) {
    case AKEYCODE_SPACE: return ' ';
    case AKEYCODE_COMMA: return sh ? '<' : ','; case AKEYCODE_PERIOD: return sh ? '>' : '.'; case AKEYCODE_MINUS: return sh ? '_' : '-';
    case AKEYCODE_EQUALS: return sh ? '+' : '='; case AKEYCODE_SLASH: return sh ? '?' : '/'; case AKEYCODE_APOSTROPHE: return sh ? '"' : '\'';
    case AKEYCODE_SEMICOLON: return sh ? ':' : ';'; case AKEYCODE_AT: return '@'; case AKEYCODE_PLUS: return '+'; case AKEYCODE_STAR: return '*'; case AKEYCODE_POUND: return '#';
    case AKEYCODE_LEFT_BRACKET: return sh ? '{' : '['; case AKEYCODE_RIGHT_BRACKET: return sh ? '}' : ']';
    default: return 0;
    }
}
static void tx_finish(int ok) {
    pthread_mutex_lock(&g_tx_mu); g_tx.ok = ok; g_tx.done = 1; pthread_cond_broadcast(&g_tx_cv); pthread_mutex_unlock(&g_tx_mu);
}
static int tx_key(AInputEvent *e) {   // every key goes to the entry while it is open
    int32_t k = AKeyEvent_getKeyCode(e);
    if (AKeyEvent_getAction(e) != AKEY_EVENT_ACTION_DOWN) return 1;
    uint64_t bit = key_bit(k);
    if (k == AKEYCODE_ENTER || k == AKEYCODE_NUMPAD_ENTER || bit == DM_BTN_PLUS) { tx_finish(1); return 1; }
    if (k == AKEYCODE_BACK || k == AKEYCODE_ESCAPE || bit == DM_BTN_MINUS) { tx_finish(0); return 1; }
    if (bit == DM_BTN_A) { int s; pthread_mutex_lock(&g_tx_mu); s = g_tx.sel; pthread_mutex_unlock(&g_tx_mu); tx_press(s); return 1; }
    pthread_mutex_lock(&g_tx_mu);
    int dx = bit == DM_BTN_LEFT ? -1 : bit == DM_BTN_RIGHT ? 1 : 0, dy = bit == DM_BTN_UP ? -1 : bit == DM_BTN_DOWN ? 1 : 0;
    if (dx || dy) g_tx.sel = ov_kb_move(g_tx.sel, dx, dy);
    else if (k == AKEYCODE_DEL || bit == DM_BTN_B) { if (g_tx.n) g_tx.text[--g_tx.n] = 0; }
    else if (bit == DM_BTN_Y) g_tx.shift = !g_tx.shift;
    else tx_add(tx_char(k, AKeyEvent_getMetaState(e)));
    pthread_mutex_unlock(&g_tx_mu);
    tx_changed();
    return 1;
}
static void tx_touch(AInputEvent *e, float W, float H) {   // a key is pressed when the finger that went down on it lifts there
    int act = AMotionEvent_getAction(e) & AMOTION_EVENT_ACTION_MASK, ai = AMotionEvent_getAction(e) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    int i = act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_UP ? 0 : ai;
    float p[4]; ov_menu_rect(W, H, p);
    int key = ov_kb_at(AMotionEvent_getX(e, (size_t)i), AMotionEvent_getY(e, (size_t)i), p);
    if (act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        pthread_mutex_lock(&g_tx_mu); g_tx.ptr = key; if (key >= 0) g_tx.sel = key; pthread_mutex_unlock(&g_tx_mu);
        if (key >= 0) tx_changed();
    } else if (act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_POINTER_UP) {
        int down; pthread_mutex_lock(&g_tx_mu); down = g_tx.ptr; g_tx.ptr = -1; pthread_mutex_unlock(&g_tx_mu);
        if (key >= 0 && key == down) tx_press(key);
    }
}
int front_text_input(const char *title, const char *sub, const char *guide, const char *initial, int max_chars, char *out, int out_cap) {
    if (!out || out_cap <= 0) return -1;
    if (!g_act || !dm_front_window()) return -1;   // the adb shell executable, or no window yet: nothing is shown
    pthread_mutex_lock(&g_tx_mu);
    const char *t = title && *title ? title : guide && *guide ? guide : sub && *sub ? sub : "Enter text";
    snprintf(g_tx.title, sizeof g_tx.title, "%s", t);
    g_tx.n = 0; g_tx.text[0] = 0;
    for (const char *s = initial ? initial : ""; *s && g_tx.n < (int)sizeof g_tx.text - 1; s++) if ((unsigned char)*s >= 32 && (unsigned char)*s < 127) g_tx.text[g_tx.n++] = *s;   // ASCII of the initial text
    g_tx.text[g_tx.n] = 0;
    g_tx.max = max_chars > 0 && max_chars < (int)sizeof g_tx.text - 1 ? max_chars : (int)sizeof g_tx.text - 1;
    if (g_tx.max > out_cap - 1) g_tx.max = out_cap - 1;
    g_tx.done = g_tx.ok = 0; g_tx.sel = 11; g_tx.shift = g_tx.n == 0; g_tx.ptr = -1;   // the highlight on q; a capital first, as on a phone
    pthread_mutex_unlock(&g_tx_mu);
    dm_input_set(0, 0, 0, 0, 0); dm_touch_set(NULL, 0); g_touch_btn = 0;   // nothing stays pressed in the game
    atomic_store(&g_tx_on, 1); hold_sync(); tx_changed();
    LOG("[text] entry open: \"%s\" (at most %d characters)", g_tx.title, g_tx.max);
    pthread_mutex_lock(&g_tx_mu);
    while (!g_tx.done) pthread_cond_wait(&g_tx_cv, &g_tx_mu);
    int ok = g_tx.ok; if (ok) snprintf(out, (size_t)out_cap, "%s", g_tx.text);
    pthread_mutex_unlock(&g_tx_mu);
    atomic_store(&g_tx_on, 0); hold_sync(); dm_overlay_redraw();
    LOG("[text] entry %s", ok ? "accepted" : "cancelled");
    return ok;
}

__attribute__((weak)) void dm_picture_rect(float r[4]);   // gfx_vk_present.c

static struct {
    uint64_t latched_btn;
    int32_t latched_lx, latched_ly;
    int64_t latched_until;
    float down_x, down_y;
    int64_t down_t;
    int is_down;
    int swiped;
} g_nav_touch;

static void nav_pulse(uint64_t b, int32_t lx, int32_t ly, int64_t dur_ns) {
    g_nav_touch.latched_btn = b;
    g_nav_touch.latched_lx = lx;
    g_nav_touch.latched_ly = ly;
    g_nav_touch.latched_until = mono_ns() + dur_ns;
    dm_haptics_android_tap();
}

static int hud_hit(float x, float y, float W, float H) {
    const hud_btn_t *btns = dm_hud_btns();
    int cnt = dm_hud_count();
    int best = -1; float best_d = 1e9f;
    for (int i = 0; i < cnt; i++) {
        if (!dm_hud_visible(i)) continue;
        float bx = btns[i].x * W, by = btns[i].y * H;
        float hw = btns[i].w * H * 0.5f, hh = btns[i].h * H * 0.5f;
        float pad = H * 0.018f;
        float dx = fabsf(x - bx), dy = fabsf(y - by);
        if (dx <= hw + pad && dy <= hh + pad) {
            float d = hypotf(dx, dy);
            if (d < best_d) { best_d = d; best = i; }
        }
    }
    return best;
}

static int64_t g_layer_down_t = 0;
static int g_layer_ptr = -1;
static int g_layer_long_fired = 0;
static void hud_touch_reset(void) {
    g_layer_down_t = 0;
    g_layer_ptr = -1;
    g_layer_long_fired = 0;
    memset(g_hud_ptr, 0, sizeof g_hud_ptr);
    for (int i = 0; i < HUD_MAX_BTNS; i++) atomic_store(&g_hud_press_t[i], 0);
    atomic_store(&g_hud_stick_x[0], 0); atomic_store(&g_hud_stick_y[0], 0);
    atomic_store(&g_hud_stick_x[1], 0); atomic_store(&g_hud_stick_y[1], 0);
    dm_input_set(0, 0, 0, 0, 0);
}
static void hud_layer_check_longpress(void) {
    if (g_layer_down_t > 0 && !g_layer_long_fired && mono_ns() - g_layer_down_t >= 450000000LL) {
        hud_touch_reset();
        g_layer_long_fired = 1;
        dm_haptics_android_tap();
        settings_save();
        open_launcher_settings(g_act);
    }
}

static void touch_event_legacy(AInputEvent *e);
static void touch_event(AInputEvent *e) {
    if (!dm_hud_active()) { touch_event_legacy(e); return; }
    ANativeWindow *w = phone_window(); float W = w ? (float)ANativeWindow_getWidth(w) : 1, H = w ? (float)ANativeWindow_getHeight(w) : 1;
    if (atomic_load(&g_tx_on)) { tx_touch(e, W, H); return; }
    if (atomic_load(&g_menu) || atomic_load(&g_launcher_active) || atomic_load(&g_crash_state)) { menu_touch(e, W, H); return; }
    int act = AMotionEvent_getAction(e) & AMOTION_EVENT_ACTION_MASK, ai = AMotionEvent_getAction(e) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    size_t pc = AMotionEvent_getPointerCount(e);
    const hud_btn_t *btns = dm_hud_btns();
    int cnt = dm_hud_count();
    if (act == AMOTION_EVENT_ACTION_DOWN) {
        // Fresh primary touch: never allow a stale long-press state from before pause to swallow input
        g_layer_long_fired = 0;
        g_layer_down_t = 0;
        g_layer_ptr = -1;
    }
    if (act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        int i = act == AMOTION_EVENT_ACTION_DOWN ? 0 : ai, id = AMotionEvent_getPointerId(e, (size_t)i) & 31;
        float x = AMotionEvent_getX(e, (size_t)i), y = AMotionEvent_getY(e, (size_t)i);
        int c = hud_hit(x, y, W, H);
        g_hud_ptr[id] = c + 1;
        if (c >= 0 && c < cnt && btns[c].kind == HUD_KIND_LAYER) {
            g_layer_down_t = mono_ns();
            g_layer_ptr = id;
            g_layer_long_fired = 0;
        }
        if (!atomic_load(&g_overlay) && !atomic_load(&g_pads)) { atomic_store(&g_overlay, 1); dm_haptics_android_device(-1); }
    }
    hud_layer_check_longpress();
    if (g_layer_long_fired) {
        if (act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_CANCEL) {
            g_layer_long_fired = 0; g_layer_down_t = 0; g_layer_ptr = -1;
        }
        return;
    }
    uint64_t btn = 0; int32_t lx = 0, ly = 0, rx = 0, ry = 0; int steer_l = 0, steer_r = 0; float sx = 0, sy = 0, rx_f = 0, ry_f = 0;
    int new_held[HUD_MAX_BTNS]; memset(new_held, 0, sizeof new_held);
    dm_touch t[16]; int n = 0;
    float pic[4] = {0, 0, 1, 1}; if (dm_picture_rect) dm_picture_rect(pic); if (pic[2] <= 0 || pic[3] <= 0) pic[2] = pic[3] = 1;
    int switch_layer = 0;
    for (size_t i = 0; i < pc; i++) {
        int id = AMotionEvent_getPointerId(e, i) & 31;
        int lifted = act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_CANCEL || (act == AMOTION_EVENT_ACTION_POINTER_UP && (int)i == ai);
        float x = AMotionEvent_getX(e, i), y = AMotionEvent_getY(e, i);
        int c = g_hud_ptr[id] - 1;
        if (lifted) {
            if (c >= 0 && c < cnt && btns[c].kind == HUD_KIND_LAYER) {
                if (!g_layer_long_fired && act != AMOTION_EVENT_ACTION_CANCEL) switch_layer = 1;
                if (id == g_layer_ptr) { g_layer_down_t = 0; g_layer_ptr = -1; }
                g_layer_long_fired = 0;
            } else if (id == g_layer_ptr) {
                g_layer_down_t = 0; g_layer_ptr = -1; g_layer_long_fired = 0;
            }
            g_hud_ptr[id] = 0;
            continue;
        }
        if (c < 0 || c >= cnt || !dm_hud_visible(c)) {
            if (c >= 0 && c < cnt) g_hud_ptr[id] = 0;
            if (n < 16) { t[n].id = (uint32_t)id & 15; t[n].x = (x / W - pic[0]) / pic[2]; t[n].y = (y / H - pic[1]) / pic[3]; n++; }
            continue;
        }
        new_held[c] = 1;
        const hud_btn_t *b = &btns[c];
        if (b->kind == HUD_KIND_STEER_L) steer_l = 1;
        else if (b->kind == HUD_KIND_STEER_R) steer_r = 1;
        else if (b->kind == HUD_KIND_STEER_STICK) {
            float bx = b->x * W, by = b->y * H, r = b->w * H * 0.5f;
            float dx = (x - bx) / (r > 1 ? r : 1), dy = (y - by) / (r > 1 ? r : 1);
            float m = sqrtf(dx * dx + dy * dy); if (m > 1) { dx /= m; dy /= m; }
            sx = dx; sy = dy;
            lx = (int32_t)(dx * DM_STICK_MAX); ly = (int32_t)(-dy * DM_STICK_MAX);
        } else if (b->kind == HUD_KIND_STICK_R) {
            float bx = b->x * W, by = b->y * H, r = b->w * H * 0.5f;
            float dx = (x - bx) / (r > 1 ? r : 1), dy = (y - by) / (r > 1 ? r : 1);
            float m = sqrtf(dx * dx + dy * dy); if (m > 1) { dx /= m; dy /= m; }
            rx_f = dx; ry_f = dy;
            rx = (int32_t)(dx * DM_STICK_MAX); ry = (int32_t)(-dy * DM_STICK_MAX);
        } else if (b->kind == HUD_KIND_BTN) {
            btn |= b->btn;
        }
    }
    if (steer_l && !steer_r) lx = -DM_STICK_MAX;
    else if (steer_r && !steer_l) lx = DM_STICK_MAX;
    int64_t now = mono_ns();
    int any_down = 0;
    for (int i = 0; i < HUD_MAX_BTNS; i++) {
        if (new_held[i] && !atomic_load(&g_hud_press_t[i])) { atomic_store(&g_hud_press_t[i], now); any_down = 1; }
        else if (!new_held[i]) atomic_store(&g_hud_press_t[i], 0);
    }
    if (any_down) dm_haptics_android_tap();
    atomic_store(&g_hud_stick_x[0], (int)(sx * 10000));
    atomic_store(&g_hud_stick_y[0], (int)(sy * 10000));
    atomic_store(&g_hud_stick_x[1], (int)(rx_f * 10000));
    atomic_store(&g_hud_stick_y[1], (int)(ry_f * 10000));
    dm_input_set(btn, lx, ly, rx, ry);
    dm_touch_set(t, n);
    if (switch_layer) {
#if DM_GAME_PROGRAM_ID == 0x0100DBF01000A000ULL
        int nl = (atomic_load(&g_hud_layer) == HUD_LAYER_MENU) ? HUD_LAYER_RACER : HUD_LAYER_MENU;
#else
        int nl = (atomic_load(&g_hud_layer) + 1) % HUD_LAYER_COUNT;
#endif
        atomic_store(&g_hud_layer, nl);
        if (nl == HUD_LAYER_COP || nl == HUD_LAYER_RACER) atomic_store(&g_hud_drive_layer, nl);
        atomic_fetch_add(&g_hud_ver, 1);
        memset(g_hud_ptr, 0, sizeof g_hud_ptr);
        for (int i = 0; i < HUD_MAX_BTNS; i++) atomic_store(&g_hud_press_t[i], 0);
        dm_haptics_android_tap();
        dm_overlay_redraw();
    }
}
static void touch_event_legacy(AInputEvent *e) {
    ANativeWindow *w = phone_window(); float W = w ? (float)ANativeWindow_getWidth(w) : 1, H = w ? (float)ANativeWindow_getHeight(w) : 1;
    if (atomic_load(&g_tx_on)) { tx_touch(e, W, H); return; }   // the text entry's keys
    if (atomic_load(&g_menu) || atomic_load(&g_launcher_active) || atomic_load(&g_crash_state)) { if (atomic_load(&g_edit)) ed_touch(e, W, H); else if (atomic_load(&g_sp_on)) sp_touch(e, W, H); else menu_touch(e, W, H); return; }
    int act = AMotionEvent_getAction(e) & AMOTION_EVENT_ACTION_MASK, ai = AMotionEvent_getAction(e) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    size_t pc = AMotionEvent_getPointerCount(e);
    if (act == AMOTION_EVENT_ACTION_DOWN || act == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        int i = act == AMOTION_EVENT_ACTION_DOWN ? 0 : ai, id = AMotionEvent_getPointerId(e, (size_t)i) & 31;
        float x = AMotionEvent_getX(e, (size_t)i), y = AMotionEvent_getY(e, (size_t)i);
        int c = ctl_at(x, y, W, H);
        g_ptr_ctl[id] = c + 1;
        if (c >= 0 && OV_CTLS[c].kind == OV_MENU) { atomic_store(&g_menu_t, mono_ns()); dm_haptics_android_tap(); menu_grab(id, &OV_CTLS[c], x, y, W, H); }
        if (!atomic_load(&g_overlay) && !atomic_load(&g_pads)) { atomic_store(&g_overlay, 1); dm_haptics_android_device(-1); }   // a touch brings the gamepad back (not over an attached controller)
        if (dm_is_in_race && !dm_is_in_race() && (c < 0 || OV_CTLS[c].kind != OV_MENU)) {
            g_nav_touch.down_x = x;
            g_nav_touch.down_y = y;
            g_nav_touch.down_t = mono_ns();
            g_nav_touch.is_down = 1;
            g_nav_touch.swiped = 0;
        }
    } else if (act == AMOTION_EVENT_ACTION_MOVE && g_nav_touch.is_down && dm_is_in_race && !dm_is_in_race()) {
        float x = AMotionEvent_getX(e, 0), y = AMotionEvent_getY(e, 0);
        float dx = x - g_nav_touch.down_x, dy = y - g_nav_touch.down_y;
        float dist = sqrtf(dx * dx + dy * dy);
        if (dist > H * 0.08f) {
            g_nav_touch.swiped = 1;
            if (fabsf(dx) > fabsf(dy)) {
                if (dx > 0) nav_pulse(DM_BTN_RIGHT, 32767, 0, 150000000ll);
                else nav_pulse(DM_BTN_LEFT, -32767, 0, 150000000ll);
            } else {
                if (dy > 0) nav_pulse(DM_BTN_DOWN, 0, -32767, 150000000ll);
                else nav_pulse(DM_BTN_UP, 0, 32767, 150000000ll);
            }
            g_nav_touch.down_x = x;
            g_nav_touch.down_y = y;
        }
    }
    uint64_t btn = 0; int32_t lx = 0, ly = 0, rx = 0, ry = 0; float kn[2][2] = {{0, 0}, {0, 0}}; int open = 0, held[2] = {0, 0};
    dm_touch t[16]; int n = 0;
    float pic[4] = {0, 0, 1, 1}; if (dm_picture_rect) dm_picture_rect(pic); if (pic[2] <= 0 || pic[3] <= 0) pic[2] = pic[3] = 1;   // gfx_vk_present.c: the picture inside the window
    for (size_t i = 0; i < pc; i++) {
        int id = AMotionEvent_getPointerId(e, i) & 31;
        int lifted = act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_CANCEL || (act == AMOTION_EVENT_ACTION_POINTER_UP && (int)i == ai);
        float x = AMotionEvent_getX(e, i), y = AMotionEvent_getY(e, i);
        int c = g_ptr_ctl[id] - 1;
        if (lifted) {
            if (c >= 0 && OV_CTLS[c].kind == OV_MENU) {   // a tap opens the menu; a drag leaves the button where it is
                atomic_store(&g_menu_t, 0);
                if (id == g_drag.id && g_drag.moved) { settings_save(); float mx = 0, my = 0, ms; dm_overlay_custom(dm_overlay_layout(), c, &mx, &my, &ms); LOG("[overlay] menu button moved to %.3f, %.3f", mx, my); }
                else open = act != AMOTION_EVENT_ACTION_CANCEL;
                if (id == g_drag.id) g_drag.id = -1;
            } else if (g_nav_touch.is_down && dm_is_in_race && !dm_is_in_race()) {
                int64_t dur = mono_ns() - g_nav_touch.down_t;
                if (!g_nav_touch.swiped && dur < 600000000ll) {
                    float nx = x / W, ny = y / H;
                    if (nx < 0.22f && ny > 0.70f) {
                        nav_pulse(DM_BTN_B, 0, 0, 150000000ll);
                    } else if (nx > 0.85f && ny < 0.20f) {
                        nav_pulse(DM_BTN_PLUS, 0, 0, 150000000ll);
                    } else if (nx < 0.18f) {
                        nav_pulse(DM_BTN_LEFT, -32767, 0, 150000000ll);
                    } else if (nx > 0.82f && ny >= 0.20f && ny <= 0.70f) {
                        nav_pulse(DM_BTN_RIGHT, 32767, 0, 150000000ll);
                    } else {
                        nav_pulse(DM_BTN_A, 0, 0, 150000000ll);
                    }
                }
                g_nav_touch.is_down = 0;
            }
            g_ptr_ctl[id] = 0; continue;
        }
        if (c < 0) { if (n < 16) { t[n].id = (uint32_t)id & 15; t[n].x = (x / W - pic[0]) / pic[2]; t[n].y = (y / H - pic[1]) / pic[3]; n++; } continue; }   // relative to the game's picture
        const ov_ctl *k = &OV_CTLS[c];
        if (k->kind == OV_MENU) { if (id == g_drag.id) menu_drag(k, x, y, W, H); continue; }
        float b[4]; ov_box(k, W, H, b);
        float dx = (x - b[0]) / b[2], dy = (y - b[1]) / b[2], m = sqrtf(dx * dx + dy * dy);   // in the control's half widths (a stick's or the d-pad's radius)
        if (k->kind == OV_BUTTON) btn |= ov_button_bits(OV_CTLS, k, x, y, W, H);
        else if (k->kind == OV_DPAD) {
            if (m > 0.25f) { float a = atan2f(dy, dx); int s = (int)lroundf(a / (3.14159265f / 4)) & 7;   // 8 directions, 0 = right, clockwise (y grows downward)
                static const uint64_t dir[8] = {DM_BTN_RIGHT, DM_BTN_RIGHT | DM_BTN_DOWN, DM_BTN_DOWN, DM_BTN_DOWN | DM_BTN_LEFT, DM_BTN_LEFT, DM_BTN_LEFT | DM_BTN_UP, DM_BTN_UP, DM_BTN_UP | DM_BTN_RIGHT};
                btn |= dir[s]; }
        } else {
            if (m > 1) { dx /= m; dy /= m; }
            kn[k->kind == OV_STICK_R][0] = dx; kn[k->kind == OV_STICK_R][1] = dy; held[k->kind == OV_STICK_R] = 1;   // the knob follows the finger (to the ring)
            int32_t sx = (int32_t)(dx * DM_STICK_MAX), sy = (int32_t)(-dy * DM_STICK_MAX);
            if (k->kind == OV_STICK_L) {
                if (atomic_load(&g_set_steer) == 1) {
                    // BUTTONS STEERING MODE: Left half turns full left, right half turns full right!
                    if (dx < -0.05f) { sx = -DM_STICK_MAX; btn |= DM_BTN_LEFT; }
                    else if (dx > 0.05f) { sx = DM_STICK_MAX; btn |= DM_BTN_RIGHT; }
                    else sx = 0;
                    sy = 0;
                }
                lx = sx; ly = sy;
            } else { rx = sx; ry = sy; }
        }
    }
    if (btn & DM_BTN_LEFT) lx = -DM_STICK_MAX;
    else if (btn & DM_BTN_RIGHT) lx = DM_STICK_MAX;
    uint64_t down = btn & ~g_touch_btn, up = g_touch_btn & ~btn; int64_t now = mono_ns(); g_touch_btn = btn;
    for (int b = 0; b < 16; b++) { if (down >> b & 1) atomic_store(&g_press_t[b], now); else if (up >> b & 1) atomic_store(&g_press_t[b], 0); }
    if (down) dm_haptics_android_tap();   // a tick for each button (or d-pad direction) the finger reaches
    for (int s = 0; s < 2; s++) for (int a = 0; a < 2; a++) atomic_store(&g_knob[s][a], (int)(kn[s][a] * 10000));
    for (int s = 0; s < 2; s++) if (!held[s]) atomic_store(&g_stick_t[s], 0); else if (!atomic_load(&g_stick_t[s])) atomic_store(&g_stick_t[s], now);
    if (dm_is_in_race && !dm_is_in_race() && g_nav_touch.latched_until > now) {
        btn |= g_nav_touch.latched_btn;
        if (g_nav_touch.latched_lx) lx = g_nav_touch.latched_lx;
        if (g_nav_touch.latched_ly) ly = g_nav_touch.latched_ly;
    }
    dm_input_set(btn, lx, ly, rx, ry);
    dm_touch_set(t, n);
    if (open) menu_open(-1);
}
static int handle_event(AInputEvent *e) {
    int32_t src = AInputEvent_getSource(e), type = AInputEvent_getType(e);
    if (type == AINPUT_EVENT_TYPE_KEY) {
        if (atomic_load(&g_tx_on)) return tx_key(e);   // the text entry takes every key while it is open
        int32_t k = AKeyEvent_getKeyCode(e), down = AKeyEvent_getAction(e) == AKEY_EVENT_ACTION_DOWN;
        if (k == AKEYCODE_BACK || k == AKEYCODE_BUTTON_MODE || k == AKEYCODE_MENU) {
            return 1;
        }
        uint64_t bit = key_bit(k);
        if (!bit) {   // the rest: the system's. A controller's key nothing maps is logged once, so a new controller's menu key can be found
            static uint8_t seen[64];
            if ((src & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD && down && k >= 0 && k < 512 && !(seen[k >> 3] >> (k & 7) & 1)) {
                seen[k >> 3] |= (uint8_t)(1 << (k & 7)); LOG("[input] controller key %d (device %d): not mapped", k, AInputEvent_getDeviceId(e)); }
            return 0;
        }
        atomic_store(&g_overlay, 0); g_pad_used = 1; atomic_store(&g_pad_in, AInputEvent_getDeviceId(e)); dm_haptics_android_device(AInputEvent_getDeviceId(e));   // a controller is in use: the gamepad steps aside (until a touch)
        if (atomic_load(&g_menu)) { if (down && AKeyEvent_getRepeatCount(e) == 0) menu_key(bit); return 1; }
        if (down) g_btn |= bit; else if (AKeyEvent_getAction(e) == AKEY_EVENT_ACTION_UP) g_btn &= ~bit;
        dm_pad_players(1); pad_publish(); return 1;
    }
    if (atomic_load(&g_tx_on) && ((src & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK || (src & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD)) {
        // the d-pad (reported as a hat on Retroid and many Android handhelds) or the left stick moves the text-entry highlight on edge transitions, as the pause menu uses the hat; touch taps the keys (tx_touch)
        static float thx, thy;
        float hx = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_HAT_X, 0), hy = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_HAT_Y, 0);
        float sx = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_X, 0), sy = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_Y, 0);
        float x = fabsf(sx) > fabsf(hx) ? sx : hx, y = fabsf(sy) > fabsf(hy) ? sy : hy;
        int dx = 0, dy = 0;
        if (y < -0.5f && thy >= -0.5f) dy = -1; else if (y > 0.5f && thy <= 0.5f) dy = 1;
        if (x < -0.5f && thx >= -0.5f) dx = -1; else if (x > 0.5f && thx <= 0.5f) dx = 1;
        thx = x; thy = y;
        if (dx || dy) { pthread_mutex_lock(&g_tx_mu); g_tx.sel = ov_kb_move(g_tx.sel, dx, dy); pthread_mutex_unlock(&g_tx_mu); tx_changed(); }
        return 1;
    }
    if ((src & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK || (src & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD) {
        g_pad_used = 1; atomic_store(&g_pad_in, AInputEvent_getDeviceId(e)); dm_haptics_android_device(AInputEvent_getDeviceId(e));
        if (atomic_load(&g_menu)) {   // the hat moves the selection
            static float hx, hy; float x = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_HAT_X, 0), y = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_HAT_Y, 0);
            if (y < -0.5f && hy >= -0.5f) menu_key(DM_BTN_UP); else if (y > 0.5f && hy <= 0.5f) menu_key(DM_BTN_DOWN);
            if (x < -0.5f && hx >= -0.5f) menu_key(DM_BTN_LEFT); else if (x > 0.5f && hx <= 0.5f) menu_key(DM_BTN_RIGHT);
            hx = x; hy = y; return 1;
        }
        g_ax[0] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_X, 0); g_ax[1] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_Y, 0);
        g_ax[2] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_Z, 0); g_ax[3] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_RZ, 0);
        g_ax[4] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_LTRIGGER, 0); g_ax[5] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_RTRIGGER, 0);
        g_ax[6] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_HAT_X, 0); g_ax[7] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_HAT_Y, 0);
        if (g_ax[4] == 0) g_ax[4] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_BRAKE, 0); if (g_ax[5] == 0) g_ax[5] = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_GAS, 0);
        dm_pad_players(1); pad_publish(); return 1;
    }
    if ((src & AINPUT_SOURCE_TOUCHSCREEN) == AINPUT_SOURCE_TOUCHSCREEN) { touch_event(e); return 1; }
    return 0;
}
static int on_input(int fd, int events, void *data) {
    (void)fd; (void)events; (void)data;
    AInputEvent *e;
    while (g_queue && AInputQueue_getEvent(g_queue, &e) >= 0) {
        // no preDispatch: the app shows no soft keyboard (the text entry draws its own), and the IME's pre-dispatch swallowed a keyboard's letter keys
        AInputQueue_finishEvent(g_queue, e, handle_event(e));
    }
    return 1;
}
static void ext_touch_drain(void) {
    pthread_mutex_lock(&g_ext_touch_mu);
    ext_touch *item = g_ext_touch_head; g_ext_touch_head = g_ext_touch_tail = NULL;
    pthread_mutex_unlock(&g_ext_touch_mu);
    while (item) { ext_touch *next = item->next; if (dm_external_active() && item->epoch == atomic_load(&g_external_epoch)) handle_event((AInputEvent *)item->event); g_input_release(item->event); free(item); item = next; }
}
// ---- shaking the device: the controller is shaken (DM_BTN_SHAKE: its six-axis sensor, hle_hid.c; Super Mario Odyssey's cap throw), as the iOS front end does with the phone ----
// The accelerometer at 60 Hz on the input thread's looper (no permission needed): gravity is followed by a slow low-pass (about 0.8 s), and a sample whose acceleration beyond it
// exceeds DM_SHAKE_G (1.5 G by default; env.txt overrides) is a hit. The controller is shaken until 120 ms after the last hit: a flick is one shake (the host finishes it as a whole
// cycle) and shaking on keeps it going. It goes through player 1's controller path, so it adds to the on-screen gamepad and a controller alike. Off while the app is in the background
// ---- the device's motion: player 1's six-axis sensor turns as the device does (dm_motion_set, hle_hid.c), as the Joy-Cons turn with the console in handheld mode (aiming
// by motion: The Legend of Zelda: Tears of the Kingdom's bow). The gyroscope at 200 Hz (the Switch sensor's rate) with the latest accelerometer sample, in the screen's frame
// (x right, y to the top edge, z out of the screen: Android gives them in the device's natural orientation, so they turn with the display's rotation, read through JNI every
// 250 ms because a 180-degree flip in sensorLandscape sends no configuration change), angular velocity in revolutions / s and gravity's direction in G (the opposite sign of
// Android's). The same mapping as yuzu's Android front end (EmulationActivity: rotation 270 = (y, -x, z), 90 = (-y, x, z); yuzu divides by 6 for 2 pi). DM_MOTION=0 turns it off
// (the sensor at rest, as before); DM_MOTION_LOG=1 logs the mapped values once a second. Off in the background with the accelerometer
static ASensorEventQueue *g_sq; static const ASensor *g_accel, *g_gyro;
static void shake_sensor(int on) {
    if (!g_sq || !g_accel) return;
    // the rate goes with the registration: enableSensor + setEventRate left it at the default 200 ms on the Y700 (dumpsys sensorservice), too slow for a flick.
    // 200 Hz with the gyroscope (its samples carry the latest acceleration), 60 Hz for shaking alone
    if (on) ASensorEventQueue_registerSensor(g_sq, g_accel, g_gyro ? 5000 : 16667, 0); else ASensorEventQueue_disableSensor(g_sq, g_accel);
    if (g_gyro) { if (on) ASensorEventQueue_registerSensor(g_sq, g_gyro, 5000, 0); else ASensorEventQueue_disableSensor(g_sq, g_gyro); }
}
static JNIEnv *g_ienv; static jobject g_display; static jmethodID g_mRotation;   // the input thread's JNI: Display.getRotation
static int g_rot;   // the display's rotation, Surface.ROTATION_0..270 = 0..3
static void rotation_start(void) {
    JavaVM *vm = g_act ? g_act->vm : NULL; JNIEnv *E;
    if (!vm || (*vm)->AttachCurrentThread(vm, &E, NULL) != JNI_OK) { LOG("[RED] front end: the input thread cannot attach to the Java VM: motion keeps rotation 0"); return; }
    jclass cA = (*E)->GetObjectClass(E, g_act->clazz); jmethodID mWm = (*E)->GetMethodID(E, cA, "getWindowManager", "()Landroid/view/WindowManager;");
    jobject wm = mWm ? (*E)->CallObjectMethod(E, g_act->clazz, mWm) : NULL; if (jx(E) || !wm) { LOG("[RED] front end: no WindowManager: motion keeps rotation 0"); return; }
    jclass cWm = (*E)->FindClass(E, "android/view/WindowManager"), cD = (*E)->FindClass(E, "android/view/Display");
    jmethodID mDisp = cWm ? (*E)->GetMethodID(E, cWm, "getDefaultDisplay", "()Landroid/view/Display;") : NULL; if (jx(E) || !mDisp || !cD) return;
    jobject d = (*E)->CallObjectMethod(E, wm, mDisp); g_mRotation = (*E)->GetMethodID(E, cD, "getRotation", "()I"); if (jx(E) || !d || !g_mRotation) return;
    g_display = (*E)->NewGlobalRef(E, d); g_ienv = E;
}
static void rotation_poll(int64_t now) {
    static int64_t next; static int first = 1;
    if (!g_display || now < next) return;
    next = now + 250000000;
    int r = (*g_ienv)->CallIntMethod(g_ienv, g_display, g_mRotation); if (jx(g_ienv)) return;
    if ((r & 3) != g_rot || first) LOG("front end: display rotation %d degrees: motion axes follow it", (r & 3) * 90);
    g_rot = r & 3; first = 0;
}
static void motion_feed(const ASensorEvent *e, const double acc[3]) {   // a gyroscope sample with the latest acceleration (device frame, m/s^2) → the host
    static int log = -1; static int64_t logged;
    if (log < 0) { const char *v = getenv("DM_MOTION_LOG"); log = v && atoi(v) > 0; }
    rotation_poll(e->timestamp);
    double g[3] = {e->vector.x, e->vector.y, e->vector.z}, a[3] = {acc[0], acc[1], acc[2]};
    // device (natural orientation) → screen: 90 = (-y, x), 180 = (-x, -y), 270 = (y, -x); z stays
    for (double *v = g; v; v = v == g ? a : NULL) { double x = v[0], y = v[1];
        switch (g_rot) { case 1: v[0] = -y; v[1] = x; break; case 2: v[0] = -x; v[1] = -y; break; case 3: v[0] = y; v[1] = -x; break; default: break; } }
    float fa[3], fg[3];
    for (int i = 0; i < 3; i++) { fg[i] = (float)(g[i] / (2 * M_PI)); fa[i] = (float)(-a[i] / ASENSOR_STANDARD_GRAVITY); }
    dm_motion_set(fa, fg, e->timestamp);
    if (log && e->timestamp - logged >= 1000000000) { logged = e->timestamp;
        LOG("front end: motion (rotation %d) acc %+.2f %+.2f %+.2f G, gyro %+.3f %+.3f %+.3f rev/s", g_rot * 90, fa[0], fa[1], fa[2], fg[0], fg[1], fg[2]); }
}
static int on_sensor(int fd, int events, void *data) {
    (void)fd; (void)events; (void)data;
    static double thr, gx, gy, gz, peak, acc[3] = {0, 0, ASENSOR_STANDARD_GRAVITY}; static int64_t last = -1, prev_t; static int init;
    if (!thr) { const char *e = getenv("DM_SHAKE_G"); thr = e && atof(e) > 0 ? atof(e) : 1.5; }
    ASensorEvent ev[16]; ssize_t n;
    while ((n = ASensorEventQueue_getEvents(g_sq, ev, 16)) > 0) for (ssize_t i = 0; i < n; i++) {
        if (ev[i].type == ASENSOR_TYPE_GYROSCOPE) { motion_feed(&ev[i], acc); continue; }
        if (ev[i].type != ASENSOR_TYPE_ACCELEROMETER) continue;
        acc[0] = ev[i].acceleration.x; acc[1] = ev[i].acceleration.y; acc[2] = ev[i].acceleration.z;
        double x = ev[i].acceleration.x / ASENSOR_STANDARD_GRAVITY, y = ev[i].acceleration.y / ASENSOR_STANDARD_GRAVITY, z = ev[i].acceleration.z / ASENSOR_STANDARD_GRAVITY;
        if (!init) { gx = x; gy = y; gz = z; init = 1; prev_t = ev[i].timestamp; }
        double dx = x - gx, dy = y - gy, dz = z - gz, g = sqrt(dx * dx + dy * dy + dz * dz);
        // gravity's low-pass: 0.02 a sample at 60 Hz, about 0.8 s, whatever the rate (200 Hz with the gyroscope)
        double dt = (double)(ev[i].timestamp - prev_t) / 1e9, k = 1 - exp(-(dt > 0 && dt < 0.5 ? dt : 1 / 60.0) / 0.825); prev_t = ev[i].timestamp;
        gx += (x - gx) * k; gy += (y - gy) * k; gz += (z - gz) * k;
        if (g > thr) { if (last < 0) peak = 0; last = ev[i].timestamp; peak = fmax(peak, g); }
        int on = last >= 0 && ev[i].timestamp - last < 120000000;
        if (!on && last >= 0) { LOG("front end: device shaken (peak %.1f G)", peak); last = -1; }
        uint64_t want = on ? DM_BTN_SHAKE : 0;
        if (want != g_shake_btn) { g_shake_btn = want; pad_publish(); }
    }
    return 1;
}
static void shake_start(void) {
    ASensorManager *m = ASensorManager_getInstanceForPackage(NULL);
    g_accel = m ? ASensorManager_getDefaultSensor(m, ASENSOR_TYPE_ACCELEROMETER) : NULL;
    if (!g_accel) { LOG("front end: no accelerometer, shaking the device does nothing"); return; }
    g_sq = ASensorManager_createEventQueue(m, g_ilooper, 2, on_sensor, NULL);
    const char *e = getenv("DM_SHAKE_G"), *mo = getenv("DM_MOTION");
    LOG("front end: shaking the device shakes the controller (threshold %.2f G)", e && atof(e) > 0 ? atof(e) : 1.5);
    if (!(mo && !atoi(mo))) {
        g_gyro = ASensorManager_getDefaultSensor(m, ASENSOR_TYPE_GYROSCOPE);
        if (g_gyro) { rotation_start(); LOG("front end: the device's gyroscope (%s) moves the controller's six-axis sensor", ASensor_getName(g_gyro)); }
        else LOG("front end: no gyroscope: the controller's six-axis sensor stays at rest");
    } else LOG("front end: DM_MOTION=0: the controller's six-axis sensor stays at rest");
    shake_sensor(!atomic_load(&g_bg));
}
static void *input_thread(void *a) {
    (void)a; g_ilooper = ALooper_prepare(0);
    shake_start();
    uint64_t prev = 0, latched = 0, sample = 0; int64_t since = 0;
    for (;;) {
        int64_t now_t = mono_ns();
        int nav_active = g_nav_touch.latched_until > now_t;
        int layer_hold = g_layer_down_t > 0 && !g_layer_long_fired;
        ALooper_pollOnce(latched || nav_active || layer_hold ? 20 : -1, NULL, NULL, NULL);
        hud_layer_check_longpress();
        if (g_nav_touch.latched_until && mono_ns() >= g_nav_touch.latched_until) {
            g_nav_touch.latched_until = 0;
            g_nav_touch.latched_btn = 0;
            g_nav_touch.latched_lx = 0;
            g_nav_touch.latched_ly = 0;
            dm_input_set(0, 0, 0, 0, 0);
        }
        ext_touch_drain();
        if (!dm_external_active()) { prev = latched = 0; atomic_store(&g_ext_presses, 0); atomic_store(&g_ext_touch_enabled, 0); continue; }
        if (atomic_load(&g_ext_touch_enabled)) continue;
        int toggle = atomic_exchange(&g_ext_menu, 0);
        if (toggle & 1) { if (atomic_load(&g_menu)) menu_close(); else menu_open(0); }
        uint64_t b = atomic_load(&g_ext_buttons), presses = atomic_exchange(&g_ext_presses, 0);
        if (atomic_load(&g_menu)) { uint64_t down = (b & ~prev) | presses; latched = 0; for (int i = 0; i < 16; i++) if (down & (1ull << i)) menu_key(1ull << i); dm_input_set(0, 0, 0, 0, 0); }
        else {
            int64_t elapsed = mono_ns() - since;
            if (latched && ((elapsed >= 20000000 && dm_input_samples() != sample) || elapsed >= 100000000)) latched = 0;
            if (presses) { latched |= presses; sample = dm_input_samples(); since = mono_ns(); }
            dm_input_set(b | latched, atomic_load(&g_ext_lx), atomic_load(&g_ext_ly), atomic_load(&g_ext_rx), atomic_load(&g_ext_ry));
        }
        prev = b;
    }
    return NULL;
}
static void on_queue_created(ANativeActivity *a, AInputQueue *q) { (void)a; g_queue = q; while (!g_ilooper) usleep(1000); AInputQueue_attachLooper(q, g_ilooper, 1, on_input, NULL); }
static void on_queue_destroyed(ANativeActivity *a, AInputQueue *q) { (void)a; AInputQueue_detachLooper(q); g_queue = NULL; }

// ---- the host ----
int main(int argc, char **argv);   // dm/host/main.c
static void crash_handler(int sig, siginfo_t *info, void *ucontext) {
    (void)ucontext;
    const char *name = sig == SIGSEGV ? "SIGSEGV (Memory access violation)" :
                       sig == SIGBUS  ? "SIGBUS (Alignment/Bus error)" :
                       sig == SIGFPE  ? "SIGFPE (Division by zero / FP error)" :
                       sig == SIGILL  ? "SIGILL (Invalid CPU instruction)" :
                       sig == SIGABRT ? "SIGABRT (Engine abort / assertion)" : "Crash Signal";
    void *addr = info ? info->si_addr : NULL;
    LOG("[CRASH] Caught %s at address %p", name, addr);
    snprintf(g_crash_reason, sizeof g_crash_reason, "%s at %p", name, addr);
    atomic_store(&g_crash_state, 1);
    atomic_store(&g_running, 0);
    fflush(stderr);
    dm_overlay_redraw();
    pthread_exit(NULL);
}

static void install_crash_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

static void *host_thread(void *a) {
    (void)a;
    char mods[600], probe[640];
    char game_dir[512];
    snprintf(game_dir, sizeof game_dir, "%s", g_romfs_path);
    char *slash = strrchr(game_dir, '/');
    if (slash) *slash = 0;
    struct stat st;
    snprintf(mods, sizeof mods, "%s/mods", g_root);
    snprintf(probe, sizeof probe, "%s/main.fixups.tsv", mods);
    if (stat(probe, &st) != 0) {
        snprintf(mods, sizeof mods, "%s/mods", game_dir);
    }
    char *argv[] = {"dmhost", mods, NULL};
    atomic_store(&g_running, 1);
    LOG("[launcher] Starting host with mods from: %s", mods);
    int rc = main(2, argv);
    LOG("host returned %d", rc);
    if (rc != 0) {
        snprintf(g_crash_reason, sizeof g_crash_reason, "Game exited with code %d", rc);
        atomic_store(&g_crash_state, 1);
        atomic_store(&g_running, 0);
        fflush(stderr);
        dm_overlay_redraw();
    } else {
        _exit(0);
    }
    return NULL;
}

static _Atomic int g_host_started = 0;
static void start_game_host(void) {
    if (!atomic_load(&g_romfs_ok)) {
        LOG("[launcher] [ERROR] Cannot start game: RomFS is missing!");
        return;
    }
    if (atomic_exchange(&g_host_started, 1)) return;
    hud_load();
    size_t ssz = 16 << 20, guard = 64 << 10;
    uint8_t *stk = mmap(NULL, ssz + guard, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    pthread_attr_t at; pthread_attr_init(&at);
    if (stk != MAP_FAILED) { mprotect(stk, guard, PROT_NONE); pthread_attr_setstack(&at, stk + guard, ssz); } else pthread_attr_setstacksize(&at, ssz);
    pthread_t t;
    if (pthread_create(&t, &at, host_thread, NULL)) LOG("[RED] cannot start the host thread"); else pthread_detach(t);
    pthread_attr_destroy(&at);
    LOG("[launcher] Game host thread launched with 720p=%d, fsr=%d, steer=%d", dm_opmode() == 0, atomic_load(&g_set_fsr), atomic_load(&g_set_steer));
}
static void env_file(const char *path) {   // KEY=VALUE per line (# comments): switches without rebuilding, as the iOS app's Documents/env.txt
    FILE *f = fopen(path, "r"); char line[1024];
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *e = line + strlen(line); while (e > line && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '='); if (!eq) continue; *eq = 0; setenv(line, eq + 1, 1);
    }
    fclose(f);
}
// ---- a RomFS outside the app's files folder (env.txt's DM_ROMFS, written by porter install --romfs-at: a game dump another app also reads, a folder on the SD card). The app
// reads it only with All files access (the appop MANAGE_EXTERNAL_STORAGE, Android 11 on) or, on Android 10, READ_EXTERNAL_STORAGE in the legacy storage view: mkapk.py asks
// for both and porter grants them over adb. Without it scoped storage gives the app none of the files another app made there, and the game would fail somewhere in its
// boot with nothing that says why: the app says so in the log, opens Android's page for the switch and ends (not yet seen on a device: the check is from Android's rules) ----
static void open_access_page(ANativeActivity *act, int sdk) {   // the app's All files access switch (Android 10: its app info page, where its permissions are)
    JNIEnv *E = act->env; jobject a = act->clazz; char uri[300];
    do {
        jclass cA = (*E)->GetObjectClass(E, a); jmethodID mPkg = (*E)->GetMethodID(E, cA, "getPackageName", "()Ljava/lang/String;");
        jstring pkg = mPkg ? (*E)->CallObjectMethod(E, a, mPkg) : NULL; if (jx(E) || !pkg) break;
        const char *pc = (*E)->GetStringUTFChars(E, pkg, NULL); snprintf(uri, sizeof uri, "package:%s", pc ? pc : ""); if (pc) (*E)->ReleaseStringUTFChars(E, pkg, pc);
        jclass cU = (*E)->FindClass(E, "android/net/Uri"); jmethodID mParse = cU ? (*E)->GetStaticMethodID(E, cU, "parse", "(Ljava/lang/String;)Landroid/net/Uri;") : NULL; if (jx(E) || !mParse) break;
        jobject u = (*E)->CallStaticObjectMethod(E, cU, mParse, (*E)->NewStringUTF(E, uri)); if (jx(E) || !u) break;
        jclass cI = (*E)->FindClass(E, "android/content/Intent"); jmethodID mNew = cI ? (*E)->GetMethodID(E, cI, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V") : NULL; if (jx(E) || !mNew) break;
        jmethodID mStart = (*E)->GetMethodID(E, cA, "startActivity", "(Landroid/content/Intent;)V"); if (jx(E) || !mStart) break;
        const char *pages[] = {sdk >= 30 ? "android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION" : "android.settings.APPLICATION_DETAILS_SETTINGS", "android.settings.APPLICATION_DETAILS_SETTINGS"};
        for (int i = 0; i < 2; i++) {   // a device without the first page (ActivityNotFoundException) gets the app's info page
            jobject it = (*E)->NewObject(E, cI, mNew, (*E)->NewStringUTF(E, pages[i]), u);
            if (!jx(E) && it) { (*E)->CallVoidMethod(E, a, mStart, it); if (!jx(E)) { LOG("RomFS: opened Android's page %s for the app", pages[i]); return; } }
        }
    } while (0);
    LOG("[RED] RomFS: Android's All files access page could not be opened: open it by hand (Settings > Apps > the game)");
}

static int check_romfs_dir(const char *dir) {
    if (!dir || !*dir) return 0;
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    char sub[600];
    snprintf(sub, sizeof sub, "%s/Data", dir);
    if (stat(sub, &st) == 0) return 1;
    snprintf(sub, sizeof sub, "%s/UI", dir);
    if (stat(sub, &st) == 0) return 1;
    snprintf(sub, sizeof sub, "%s/AUDIO", dir);
    if (stat(sub, &st) == 0) return 1;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    int files = 0;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') { files++; break; }
    }
    closedir(d);
    return files > 0;
}

static int scan_and_setup_romfs(ANativeActivity *act, int sdk) {
    (void)sdk;
    const char *env_romfs = getenv("DM_ROMFS");
    if (env_romfs && check_romfs_dir(env_romfs)) {
        snprintf(g_romfs_path, sizeof g_romfs_path, "%s", env_romfs);
        atomic_store(&g_romfs_ok, 1);
        LOG("[launcher] RomFS verified from env: %s", g_romfs_path);
        return 1;
    }
    const char *candidates[] = {
#if DM_GAME_PROGRAM_ID == 0x0100DBF01000A000ULL
        "/sdcard/Games/BPR/RomFS",
        "/sdcard/Games/BPR/romfs",
        "/sdcard/Download/BPR/RomFS",
        "/sdcard/Download/BPR/romfs",
        "/sdcard/BPR/RomFS",
        "/sdcard/BPR/romfs",
        "/storage/emulated/0/Games/BPR/RomFS",
        "/storage/emulated/0/Download/BPR/RomFS",
#else
        "/sdcard/Games/NFSHPR/RomFS",
        "/sdcard/Games/NFSHPR/romfs",
        "/sdcard/Games/NFSHP/RomFS",
        "/sdcard/Games/NFSHP/romfs",
        "/sdcard/Download/NFSHPR/RomFS",
        "/sdcard/Download/NFSHPR/romfs",
        "/sdcard/Download/NFSHP/RomFS",
        "/sdcard/Download/NFSHP/romfs",
        "/sdcard/NFSHPR/RomFS",
        "/sdcard/NFSHPR/romfs",
        "/sdcard/RomFS",
        "/sdcard/romfs",
        "/storage/emulated/0/Games/NFSHPR/RomFS",
        "/storage/emulated/0/Download/NFSHPR/RomFS",
#endif
        NULL
    };
    for (int i = 0; candidates[i]; i++) {
        if (check_romfs_dir(candidates[i])) {
            snprintf(g_romfs_path, sizeof g_romfs_path, "%s", candidates[i]);
            setenv("DM_ROMFS", g_romfs_path, 1);
            atomic_store(&g_romfs_ok, 1);
            LOG("[launcher] Auto-detected RomFS: %s", g_romfs_path);
            char game_dir[512]; snprintf(game_dir, sizeof game_dir, "%s", g_romfs_path);
            char *sl = strrchr(game_dir, '/'); if (sl) *sl = 0;
            char shp[600]; struct stat st;
            snprintf(shp, sizeof shp, "%s/shaders.dmsv", game_dir); if (stat(shp, &st) == 0) setenv("DM_VK_SHADERS", shp, 1);
            snprintf(shp, sizeof shp, "%s/env.txt", game_dir); if (stat(shp, &st) == 0) env_file(shp);
            return 1;
        }
    }
    char own[600];
    snprintf(own, sizeof own, "%s/RomFS", g_root);
    if (check_romfs_dir(own)) {
        snprintf(g_romfs_path, sizeof g_romfs_path, "%s", own);
        setenv("DM_ROMFS", g_romfs_path, 1);
        atomic_store(&g_romfs_ok, 1);
        LOG("[launcher] RomFS found in app files: %s", g_romfs_path);
        return 1;
    }
    atomic_store(&g_romfs_ok, 0);
    snprintf(g_romfs_path, sizeof g_romfs_path, "NOT FOUND (Place RomFS in /sdcard/Games/NFSHPR)");
    LOG("[launcher] [WARN] RomFS not found in any standard path");
    return 0;
}

static int romfs_readable(ANativeActivity *act, int sdk) {   // 0: the game cannot read its RomFS, and the app ends
    const char *r = getenv("DM_ROMFS"), *own[] = {g_root, act->internalDataPath}; char rr[4096], orr[4096];
    const char *rp = r && realpath(r, rr) ? rr : r;   // canonical paths: /sdcard/… is the /storage/emulated/0/… Android names the files folder by
    for (int i = 0; i < 2; i++) { const char *o = own[i] && realpath(own[i], orr) ? orr : own[i]; size_t n = o ? strlen(o) : 0;
        if (!rp || (n && !strncmp(rp, o, n) && (rp[n] == '/' || !rp[n]))) return 1; }   // the app's own folders need no permission
    JNIEnv *E = act->env; jclass c; jmethodID m; int ok = -1;   // -1: not known
    if (sdk >= 30) { c = (*E)->FindClass(E, "android/os/Environment"); m = c ? (*E)->GetStaticMethodID(E, c, "isExternalStorageManager", "()Z") : NULL; if (m) ok = (*E)->CallStaticBooleanMethod(E, c, m) ? 1 : 0; }
    else { jstring s = (*E)->NewStringUTF(E, "android.permission.READ_EXTERNAL_STORAGE"); c = (*E)->GetObjectClass(E, act->clazz);
           m = s ? (*E)->GetMethodID(E, c, "checkSelfPermission", "(Ljava/lang/String;)I") : NULL; if (m) ok = (*E)->CallIntMethod(E, act->clazz, m, s) == 0; }   // PERMISSION_GRANTED
    if (jx(E)) ok = -1;
    const char *what = sdk >= 30 ? "All files access" : "the storage permission (READ_EXTERNAL_STORAGE)";
    if (!ok) {
        LOG("[RED] RomFS: %s is outside the app's files folder, and the app does not have %s, so the game cannot read its files there: the game is not started. "
            "Allow it on the device (%s), or install again with porter install, which grants it over adb; the app opens that page and ends",
            r, what, sdk >= 30 ? "Settings > Apps > the game > All files access" : "Settings > Apps > the game > Permissions > Files and media");
        open_access_page(act, sdk); return 0;
    }
    if (ok < 0) LOG("[RED] RomFS: %s is outside the app's files folder, and whether the app has %s is not known (a Java call failed): starting the game anyway", r, what);
    struct stat st; int e = stat(r, &st) ? errno : S_ISDIR(st.st_mode) ? 0 : ENOTDIR;
    if (e) { LOG("[RED] RomFS: %s is not there (errno=%d): an SD card that is not in, or a folder moved or renamed", r, e); return 0; }
    LOG("RomFS: %s, outside the app's files folder (%s granted)", r, what);
    return 1;
}
__attribute__((visibility("default"))) void ANativeActivity_onCreate(ANativeActivity *act, void *saved, size_t saved_size) {
    (void)saved; (void)saved_size;
    g_act = act;
    int sdk; { AConfiguration *cfg = AConfiguration_new(); AConfiguration_fromAssetManager(cfg, act->assetManager); g_dpi = AConfiguration_getDensity(cfg); sdk = AConfiguration_getSdkVersion(cfg); AConfiguration_delete(cfg); }
    act->callbacks->onNativeWindowCreated = on_window_created; act->callbacks->onNativeWindowDestroyed = on_window_destroyed;
    act->callbacks->onInputQueueCreated = on_queue_created; act->callbacks->onInputQueueDestroyed = on_queue_destroyed;
    act->callbacks->onPause = on_pause; act->callbacks->onResume = on_resume; act->callbacks->onWindowFocusChanged = on_window_focus; act->callbacks->onDestroy = on_destroy;
    ANativeActivity_setWindowFlags(act, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
    static int started; if (started++) return;   // a second onCreate (configuration change) keeps the running game
    snprintf(g_root, sizeof g_root, "%s", act->externalDataPath ? act->externalDataPath : act->internalDataPath);
    char p[700];
    snprintf(p, sizeof p, "%s/log.txt", g_root); char prev[720]; snprintf(prev, sizeof prev, "%s/log.prev.txt", g_root); rename(p, prev);
    if (!freopen(p, "w", stderr)) __android_log_print(ANDROID_LOG_ERROR, "dmhost", "cannot write %s", p);
    setvbuf(stderr, NULL, _IOLBF, 0);
    setenv("DM_ROOT", g_root, 1);
    snprintf(p, sizeof p, "%s/RomFS", g_root); setenv("DM_ROMFS", p, 0);
    snprintf(p, sizeof p, "%s/save", act->internalDataPath); mkdir(p, 0700); setenv("DM_SAVE", p, 0);
    snprintf(p, sizeof p, "%s/temp", act->internalDataPath); mkdir(p, 0700); setenv("DM_TEMP", p, 0);
    snprintf(p, sizeof p, "%s/shaders.dmsv", g_root); setenv("DM_VK_SHADERS", p, 0);
    snprintf(p, sizeof p, "%s/ctl", g_root); setenv("DM_CTL", p, 0);
    setenv("DM_QOS_MAP", "1", 0);
    snprintf(p, sizeof p, "%s/env.txt", g_root); env_file(p);
#if DM_GAME_PROGRAM_ID == 0x0100DBF01000A000ULL
    env_file("/sdcard/Games/BPR/env_override.txt");
#else
    env_file("/sdcard/Games/NFSHPR/env_override.txt");
#endif
    snprintf(p, sizeof p, "%s/env_override.txt", g_root); env_file(p);
    // the save manager's requests (saves_android.c), before the host mounts the save: an import chosen in the menu or pushed by porter, an export porter asks for
    if (dm_saves_start(g_root)) { LOG("[saves] the request asked the app to end: the game is not started"); g_quit = 1; return; }
    
    // Auto-detect RomFS across standard locations
    scan_and_setup_romfs(act, sdk);
    if (atomic_load(&g_romfs_ok)) {
        if (!romfs_readable(act, sdk)) {
            LOG("[launcher] RomFS requires storage permission");
        }
    }
    
    settings_load(); dm_haptics_android_start(act, atomic_load(&g_set_rumble));
    { pthread_t w; if (!pthread_create(&w, NULL, pad_watch, act->vm)) pthread_detach(w); }
    LOG("NX2A host on Android: files %s, RomFS %s, saves %s", g_root, getenv("DM_ROMFS"), act->internalDataPath);
    pthread_t t; pthread_create(&t, NULL, input_thread, NULL); pthread_detach(t);
    install_crash_handler();
    start_game_host();
}
