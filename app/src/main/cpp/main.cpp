#include "engine.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/input.h>
#include <android/configuration.h>
#include <android/looper.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <pthread.h>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <csignal>
#include <cxxabi.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <exception>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "XCOM_PORT", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "XCOM_PORT", __VA_ARGS__)

using namespace xcom;

namespace {

// Threading model:
//  - ANativeActivity_onCreate returns immediately on the Java main thread.
//    That thread keeps its Looper running so NativeActivity delivers window
//    and input-queue callbacks.
//  - The uncapped game loop runs on a dedicated render pthread, which owns
//    the EGL display/surface/context and all GL objects.
//  - Window create/destroy are handed to the render thread with a mutex and
//    condition variable; on destroy the main thread waits until the render
//    thread has released EGL so the framework can destroy the surface safely.
struct AppState {
    ANativeActivity* activity = nullptr;
    ANativeWindow* window = nullptr; // guarded by mu
    bool windowPending = false;      // guarded by mu
    bool windowDestroyPending = false;
    bool windowReleased = false;
    bool eglOwned = false;
    bool destroyed = false;
    int pendingW = 0, pendingH = 0;  // guarded by mu
    std::atomic<bool> paused{false};
    bool threadStarted = false;
    pthread_t thread{};

    Renderer renderer;
    Game game;
    bool gameInited = false;
    // Background loading state (loading thread writes, render reads).
    std::atomic<bool> loadStarted{false};
    std::atomic<bool> loadDone{false};
    std::atomic<bool> loadOk{false};
    std::mutex statusMu;
    std::string statusLine = "Searching for X-COM Enforcer files";
    std::string loadFailure;
    pthread_t loadThread{};
    bool loadThreadStarted = false;
    std::string assetRoot;
    std::string logPath;

    std::mutex mu;
    std::condition_variable cv;

    // Input state shared between the main (input) thread and render thread.
    std::mutex inputMu;
    InputState input;
    int leftStickId = -1;
    float leftStickX = 0, leftStickY = 0;   // stick base (thumb landing point)
    float leftStickCurX = 0, leftStickCurY = 0; // current knob position
    int aimPointerId = -1;
    float aimLastX = 0, aimLastY = 0;
    float aimAccumX = 0, aimAccumY = 0; // radians accumulated since last frame
    bool fireHeld = false;
    bool altHeld = false;
    bool jumpHeld = false;
    bool sprintKeyHeld = false;
    bool autoFireOpt = false;      // Auto-Fire option state (mirrored in Game)
    int firePtr = -1, altPtr = -1, jumpPtr = -1, dodgePtr = -1;
    int autoPtr = -1, pausePtr = -1, ffPtr = -1, hintPtr = -1;
    bool dodgePulse = false, hintPulse = false, ffPulse = false;
    bool pausePulse = false, autoTogglePulse = false;
    int weaponSelectPulse = -1;
    bool weaponNextPulse = false;
    bool weaponPrevPulse = false;
    int touchW = 0, touchH = 0;
    int pendingTouchW = 0, pendingTouchH = 0;
};

AppState* gApp = nullptr;

bool FileExists(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0;
}

std::string LowerAscii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}
std::string JoinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}
bool EndsWith(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}


bool IsDir(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
bool ListDirMain(const std::string& path, std::vector<std::string>& out) {
    DIR* d = opendir(path.c_str());
    if (!d) return false;
    while (auto* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        out.emplace_back(e->d_name);
    }
    closedir(d);
    return true;
}
bool HasMapFiles(const std::string& dir) {
    std::vector<std::string> entries;
    if (!ListDirMain(dir, entries)) return false;
    for (auto& n : entries) {
        std::string low = LowerAscii(n);
        if (EndsWith(low, ".xcm") || EndsWith(low, ".unr")) return true;
    }
    return false;
}
bool IsAssetRoot2(const std::string& p) {
    if (!IsDir(p)) return false;
    if (IsDir(p + "/Maps") && HasMapFiles(p + "/Maps")) return true;
    if (IsDir(p + "/System")) return true;
    if (HasMapFiles(p)) return true;
    return false;
}
int ScoreAssetRoot(const std::string& p) {
    int s = 0;
    if (IsDir(p + "/Maps") && HasMapFiles(p + "/Maps")) s += 4;
    if (IsDir(p + "/Textures")) s += 2;
    if (IsDir(p + "/System")) s += 2;
    if (HasMapFiles(p)) s += 1;
    return s;
}

std::string ReadSavedTreeUri() {
    const char* paths[] = {
        "/sdcard/Android/data/com.xcom.enforcer/files/saf_tree_uri.txt",
        "/sdcard/Android/data/com.xcom.enforcer/files/selected_folder.txt",
        "/storage/emulated/0/Android/data/com.xcom.enforcer/files/saf_tree_uri.txt",
        "/storage/emulated/0/Android/data/com.xcom.enforcer/files/selected_folder.txt"
    };
    for (const char* p : paths) {
        std::ifstream f(p);
        if (!f) continue;
        std::string line;
        std::getline(f, line);
        if (!line.empty()) return line;
    }
    return "";
}

void RequestFolderPicker(AppState* app) {
    if (!app || !app->activity) return;
    JNIEnv* env = nullptr;
    JavaVM* vm = app->activity->vm;
    bool attached = false;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (vm->AttachCurrentThread(&env, nullptr) == JNI_OK) attached = true;
    }
    if (!env) return;
    jclass cls = env->GetObjectClass(app->activity->clazz);
    jmethodID mid = env->GetMethodID(cls, "requestFolderPicker", "()V");
    if (mid) env->CallVoidMethod(app->activity->clazz, mid);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) vm->DetachCurrentThread();
}

bool FolderButtonHit(float x, float y, int W, int H) {
    float panelW = std::min<float>((float)W * 0.86f, 980.0f);
    float panelH = std::min<float>((float)H * 0.52f, 420.0f);
    float px = ((float)W - panelW) * 0.5f;
    float py = ((float)H - panelH) * 0.42f;
    float bx0 = px + 36.0f;
    float by0 = py + panelH - 120.0f;
    float bx1 = px + panelW - 36.0f;
    float by1 = py + panelH - 80.0f;
    return x >= bx0 && x <= bx1 && y >= by0 && y <= by1;
}

// NOTE: this runs on the Java main thread, which is permanently attached to
// the VM. Never call DetachCurrentThread here: ART aborts with
// "attempting to detach while still running code".
std::vector<std::string> AssetCandidates(ANativeActivity* act) {
    std::vector<std::string> out;
    JNIEnv* env = nullptr;
    JavaVM* vm = act->vm;
    out.push_back("/sdcard/XCOMEnforcer");
    out.push_back("/sdcard/xcom_enforcer");
    out.push_back("/sdcard/Android/data/com.xcom.enforcer/files/XCOMEnforcer");
    out.push_back("/sdcard/Android/data/com.xcom.enforcer/files");
    out.push_back("/storage/emulated/0/XCOMEnforcer");
    out.push_back("/sdcard/Download");
    out.push_back("/sdcard/Downloads");
    // App-specific external files dir from JavaVM (best effort).
    if (vm && vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
        jclass actCls = env->FindClass("android/app/NativeActivity");
        jmethodID getExt = env->GetMethodID(actCls, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;");
        if (getExt) {
            jobject dir = env->CallObjectMethod(act->clazz, getExt, nullptr);
            if (dir) {
                jclass fileCls = env->FindClass("java/io/File");
                jmethodID getPath = env->GetMethodID(fileCls, "getPath", "()Ljava/lang/String;");
                auto jstr = static_cast<jstring>(env->CallObjectMethod(dir, getPath));
                if (jstr) {
                    const char* s = env->GetStringUTFChars(jstr, s);
                    std::string base(s);
                    env->ReleaseStringUTFChars(jstr, s);
                    out.push_back(base + "/XCOMEnforcer");
                    out.push_back(base);
                }
            }
        }
    }
    return out;
}

std::string ResolveAssetRoot(ANativeActivity* act, std::string* searchLog) {
    std::string log;
    std::vector<std::string> candidates = AssetCandidates(act);
    // Prefer an exact, valid root first.
    for (auto& c : candidates) {
        log += "checked: " + c + "\n";
        if (IsAssetRoot2(c)) {
            log += "FOUND ROOT: " + c + "\n";
            if (searchLog) *searchLog = log;
            Logger::Inst().Log("main", "asset root found: " + c);
            return c;
        }
    }
    // Then search a few levels deep for nested game folders.
    std::string best;
    int bestScore = -1;
    for (auto& c : candidates) {
        if (!IsDir(c)) continue;
        std::vector<std::pair<std::string,int>> q;
        q.push_back({c, 0});
        while (!q.empty()) {
            auto cur = q.back(); q.pop_back();
            if (IsAssetRoot2(cur.first)) {
                int sc = ScoreAssetRoot(cur.first);
                if (sc > bestScore) { best = cur.first; bestScore = sc; }
            }
            if (cur.second < 4) {
                std::vector<std::string> subs;
                if (ListDirMain(cur.first, subs)) {
                    for (auto& n : subs) {
                        std::string full = JoinPath(cur.first, n);
                        if (IsDir(full)) q.push_back({full, cur.second + 1});
                    }
                }
            }
        }
    }
    if (!best.empty()) {
        log += "FOUND ROOT: " + best + "\n";
        if (searchLog) *searchLog = log;
        Logger::Inst().Log("main", "asset root found: " + best);
        return best;
    }
    log += "no asset root found\n";
    if (searchLog) *searchLog = log;
    Logger::Inst().Log("main", "no asset root found; expected /sdcard/XCOMEnforcer with Maps, Textures, Sounds, System");
    return "";
}

void SetStatusLine(AppState* app, const std::string& line) {
    std::lock_guard<std::mutex> lk(app->statusMu);
    app->statusLine = line;
}

void* LoadThreadMain(void* arg) {
    AppState* app = static_cast<AppState*>(arg);
    Logger::Inst().Log("main", "loading thread started");
    SetStatusLine(app, "Searching for X-COM Enforcer files");
    app->game.SetProgressCallback([app](const std::string& m) { SetStatusLine(app, m); });
    if (app->assetRoot.empty()) {
        std::string saved = ReadSavedTreeUri();
        std::string msg = "No game files found.\n";
        if (!saved.empty()) msg += "Selected: " + saved + "\n";
        msg += "Tap SELECT GAME DATA FOLDER.\nPresets: /sdcard/XCOMEnforcer, /sdcard/Download";
        SetStatusLine(app, msg);
        Logger::Inst().Log("main", "loading skipped: no asset root");
        app->loadOk = false;
        app->loadDone = true;
        return nullptr;
    }
    bool ok = false;
    try {
        ok = app->game.Init(app->assetRoot);
    } catch (const std::exception& e) {
        Logger::Inst().Log("crash", std::string("exception during game load: ") + e.what());
        ok = false;
    } catch (...) {
        Logger::Inst().Log("crash", "unknown exception during game load");
        ok = false;
    }
    {
        std::lock_guard<std::mutex> lk(app->statusMu);
        app->loadFailure = app->game.FailureReason();
    }
    if (!ok) {
        std::string f;
        { std::lock_guard<std::mutex> lk(app->statusMu); f = app->loadFailure; }
        if (f.empty()) f = "Game load failed - check crash_log.txt";
        SetStatusLine(app, f);
        Logger::Inst().Log("main", "game load failed: " + f);
    } else {
        SetStatusLine(app, "Ready");
        Logger::Inst().Log("main", "game load finished");
    }
    app->loadOk = ok;
    app->loadDone = true;
    return nullptr;
}

void StartLoading(AppState* app) {
    if (app->loadStarted.exchange(true)) return;
    if (pthread_create(&app->loadThread, nullptr, LoadThreadMain, app) == 0) {
        app->loadThreadStarted = true;
        Logger::Inst().Log("main", "loading thread created");
    } else {
        Logger::Inst().Log("main", "failed to create loading thread");
        app->loadStarted = false;
    }
}

// Crash handler. Writes with raw write(2) only: no malloc, no locks, so it
// is safe to run from a signal handler.
void CrashSignalHandler(int sig) {
    const char msg1[] = "[crash] fatal signal received, see tombstone\n";
    (void)!::write(2, msg1, sizeof(msg1) - 1);
    char buf[128];
    int n = std::snprintf(buf, sizeof(buf), "[crash] signal %d\n", sig);
    if (n > 0) (void)!::write(2, buf, (size_t)n);
    if (gApp && !gApp->logPath.empty()) {
        int fd = ::open(gApp->logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            (void)!::write(fd, buf, (size_t)n);
            ::fsync(fd);
            ::close(fd);
        }
    }
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
    std::raise(sig);
}

void InstallCrashHandler() {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = CrashSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    const int sigs[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE};
    for (int s : sigs) sigaction(s, &sa, nullptr);
    Logger::Inst().Log("crash", "crash handler installed");
}

// Called with inputMu held.
void ProcessTouchLocked(AppState* app, int action, int pointerId, float x, float y) {
    int W = app->touchW > 0 ? app->touchW : 1080;
    int H = app->touchH > 0 ? app->touchH : 1920;
    TouchLayout L = ComputeTouchLayout((float)W, (float)H);
    auto inCircle = [](float px, float py, float cx, float cy, float r) {
        float dx = px - cx, dy = py - cy;
        return dx * dx + dy * dy <= (r * 1.25f) * (r * 1.25f);
    };
    bool down = (action == AMOTION_EVENT_ACTION_DOWN || action == AMOTION_EVENT_ACTION_POINTER_DOWN);
    bool up = (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_POINTER_UP ||
               action == AMOTION_EVENT_ACTION_CANCEL);
    bool cancel = (action == AMOTION_EVENT_ACTION_CANCEL);

    if (down) {
        // Folder picker button on the launcher/status screen.
        if (!app->gameInited && FolderButtonHit(x, y, W, H)) {
            RequestFolderPicker(app);
            return;
        }
        // Buttons first (right half / top-right). A finger on a button
        // never starts an aim drag.
        if (inCircle(x, y, L.pauseX, L.pauseY, L.pauseR)) { app->pausePtr = pointerId; app->pausePulse = true; return; }
        if (inCircle(x, y, L.ffX, L.ffY, L.ffR)) { app->ffPtr = pointerId; app->ffPulse = true; return; }
        if (inCircle(x, y, L.hintX, L.hintY, L.hintR)) { app->hintPtr = pointerId; app->hintPulse = true; return; }
        if (inCircle(x, y, L.fireX, L.fireY, L.fireR)) { app->firePtr = pointerId; app->fireHeld = true; return; }
        if (inCircle(x, y, L.jumpX, L.jumpY, L.jumpR)) { app->jumpPtr = pointerId; app->jumpHeld = true; return; }
        if (inCircle(x, y, L.altX, L.altY, L.altR)) { app->altPtr = pointerId; app->altHeld = true; return; }
        if (inCircle(x, y, L.dodgeX, L.dodgeY, L.dodgeR)) { app->dodgePtr = pointerId; app->dodgePulse = true; return; }
        if (inCircle(x, y, L.autoX, L.autoY, L.autoR)) {
            app->autoPtr = pointerId;
            app->autoFireOpt = !app->autoFireOpt;
            app->autoTogglePulse = true;
            return;
        }
        // Weapon pips bottom-center (same geometry as the HUD draw).
        {
            float pipW = 34.0f, pipGap = 8.0f, weapY = H - 44.0f;
            float x0 = W * 0.5f - (pipW * 5 + pipGap * 4) * 0.5f;
            if (y >= weapY - 14.0f && y <= weapY + 36.0f) {
                for (int i = 0; i < 5; ++i) {
                    float px0 = x0 + i * (pipW + pipGap);
                    if (x >= px0 - 6.0f && x <= px0 + pipW + 6.0f) { app->weaponSelectPulse = i; return; }
                }
            }
        }
        if (x < W * 0.5f) {
            // Floating stick: base appears where the left thumb lands.
            if (app->leftStickId == -1) {
                app->leftStickId = pointerId;
                app->leftStickX = x; app->leftStickY = y;
                app->leftStickCurX = x; app->leftStickCurY = y;
            }
        } else {
            if (app->aimPointerId == -1) {
                app->aimPointerId = pointerId;
                app->aimLastX = x; app->aimLastY = y;
            }
        }
        return;
    }
    if (up) {
        if (cancel || pointerId == app->leftStickId) {
            app->leftStickId = -1; app->input.moveX = 0; app->input.moveY = 0; app->input.sprint = false;
        }
        if (cancel || pointerId == app->aimPointerId) app->aimPointerId = -1;
        if (cancel || pointerId == app->firePtr) { app->firePtr = -1; app->fireHeld = false; }
        if (cancel || pointerId == app->altPtr) { app->altPtr = -1; app->altHeld = false; }
        if (cancel || pointerId == app->jumpPtr) { app->jumpPtr = -1; app->jumpHeld = false; }
        if (cancel || pointerId == app->dodgePtr) app->dodgePtr = -1;
        if (cancel || pointerId == app->autoPtr) app->autoPtr = -1;
        if (cancel || pointerId == app->pausePtr) app->pausePtr = -1;
        if (cancel || pointerId == app->ffPtr) app->ffPtr = -1;
        if (cancel || pointerId == app->hintPtr) app->hintPtr = -1;
        if (cancel) { app->fireHeld = false; app->altHeld = false; app->jumpHeld = false; }
        return;
    }
    if (action == AMOTION_EVENT_ACTION_MOVE) {
        if (pointerId == app->leftStickId) {
            float dx = x - app->leftStickX;
            float dy = y - app->leftStickY;
            float r = L.stickR;
            float len = std::sqrt(dx * dx + dy * dy);
            float clen = len > r ? r : len;
            float kx = len > 1e-4f ? dx / len * clen : 0.0f;
            float ky = len > 1e-4f ? dy / len * clen : 0.0f;
            app->leftStickCurX = app->leftStickX + kx;
            app->leftStickCurY = app->leftStickY + ky;
            float mag = len / r;
            if (mag > 1.0f) mag = 1.0f;
            // Dead zone, then rescale so full deflection still reaches 1.
            float m2 = mag < 0.12f ? 0.0f : (mag - 0.12f) / 0.88f;
            if (len > 1e-4f) {
                app->input.moveX = dx / len * m2;
                app->input.moveY = -dy / len * m2;
            } else {
                app->input.moveX = 0; app->input.moveY = 0;
            }
            // Sprint at the outer edge of the stick travel.
            app->input.sprint = len >= r * 0.92f;
        } else if (pointerId == app->aimPointerId) {
            float dx = x - app->aimLastX;
            float dy = y - app->aimLastY;
            app->aimLastX = x; app->aimLastY = y;
            const float kAimRadPerPx = 0.0032f;
            app->aimAccumX += dx * kAimRadPerPx;
            app->aimAccumY += dy * kAimRadPerPx;
        }
    }
}

InputState SnapshotInput(AppState* app) {
    std::lock_guard<std::mutex> lk(app->inputMu);
    InputState in = app->input;
    in.aimX = app->aimAccumX;
    in.aimY = app->aimAccumY;
    app->aimAccumX = 0;
    app->aimAccumY = 0;
    in.fire = app->fireHeld;
    in.altFire = app->altHeld;
    in.special = app->altHeld;
    in.jump = app->jumpHeld;
    in.dodge = app->dodgePulse;
    in.hint = app->hintPulse;
    in.fastForward = app->ffPulse;
    in.pauseToggle = app->pausePulse;
    in.autoFireToggle = app->autoTogglePulse;
    in.autoFire = app->autoFireOpt;
    app->dodgePulse = false; app->hintPulse = false; app->ffPulse = false;
    app->pausePulse = false; app->autoTogglePulse = false;
    in.weaponNext = app->weaponNextPulse;
    in.weaponPrev = app->weaponPrevPulse;
    in.weaponSelect = app->weaponSelectPulse;
    app->weaponNextPulse = false;
    app->weaponPrevPulse = false;
    app->weaponSelectPulse = -1;
    if (app->sprintKeyHeld) in.sprint = true;
    // Visual state for the on-screen controls.
    in.stickActive = app->leftStickId != -1;
    in.stickBaseX = app->leftStickX; in.stickBaseY = app->leftStickY;
    in.stickKnobX = app->leftStickCurX; in.stickKnobY = app->leftStickCurY;
    in.firePressed = app->fireHeld;
    in.altPressed = app->altHeld;
    in.jumpPressed = app->jumpHeld;
    in.dodgePressed = app->dodgePtr != -1;
    in.hintPressed = app->hintPtr != -1;
    in.ffPressed = app->ffPtr != -1;
    in.pausePressed = app->pausePtr != -1;
    in.autoPressed = app->autoPtr != -1;
    return in;
}

void* RenderThreadMain(void* arg) {
    AppState* app = static_cast<AppState*>(arg);
    auto prev = std::chrono::steady_clock::now();
    double fpsLogAccum = 0;
    bool eglReady = false;

    for (;;) {
        // ---- Window lifecycle (all EGL teardown/setup stays on this thread).
        {
            std::unique_lock<std::mutex> lk(app->mu);
            if (!app->windowPending && !app->windowDestroyPending && !app->destroyed) {
                app->cv.wait_for(lk, std::chrono::milliseconds(50));
            }
            bool destroyed = app->destroyed;
            if (app->windowDestroyPending || destroyed) {
                app->windowDestroyPending = false;
                if (!eglReady && !app->eglOwned) {
                    app->windowReleased = true;
                    app->cv.notify_all();
                    if (destroyed) break;
                    continue;
                }
                lk.unlock();
                app->renderer.Shutdown();
                eglReady = false;
                lk.unlock(); // wait for lock
                lk.lock();
                app->eglOwned = false;
                app->windowReleased = true;
                app->cv.notify_all();
                if (destroyed) break;
                continue;
            }
            if (app->windowPending) {
                ANativeWindow* win = app->window;
                int w = app->pendingW, h = app->pendingH;
                app->windowPending = false;
                lk.unlock();
                Logger::Inst().Log("main", "render thread creating EGL for window " +
                                   std::to_string(w) + "x" + std::to_string(h));
                if (win && app->renderer.Init(win)) {
                    eglReady = true;
                    app->renderer.Resize(w, h);
                    {
                        std::lock_guard<std::mutex> il(app->inputMu);
                        app->touchW = w;
                        app->touchH = h;
                    }
                    {
                        std::lock_guard<std::mutex> lk2(app->mu);
                        app->eglOwned = true;
                    }
                    // First frame at once: dark blue clear + status screen.
                    // Game files load on the loading thread, never here.
                    app->renderer.DrawStatusScreen("X-COM ENFORCER", "Starting", -1.0f);
                    xcom::XCom_SwapBuffers(app->renderer);
                    Logger::Inst().Log("main", "first status frame presented");
                    StartLoading(app);
                } else {
                    Logger::Inst().Log("main", "renderer init failed");
                }
                prev = std::chrono::steady_clock::now();
                continue;
            }
        }
        if (!eglReady) continue;

        // ---- Apply pending resize (main thread only stores the request).
        int newW = 0, newH = 0, oldW = 0, oldH = 0;
        {
            std::lock_guard<std::mutex> il(app->inputMu);
            newW = app->pendingTouchW; newH = app->pendingTouchH;
            oldW = app->touchW; oldH = app->touchH;
            if (newW > 0 && newH > 0 && (newW != oldW || newH != oldH)) {
                app->touchW = newW; app->touchH = newH;
            } else {
                newW = 0;
            }
        }
        if (newW > 0) app->renderer.Resize(newW, newH);

        if (app->paused.load()) {
            prev = std::chrono::steady_clock::now();
            std::unique_lock<std::mutex> lk(app->mu);
            if (!app->windowPending && !app->windowDestroyPending && !app->destroyed) {
                app->cv.wait_for(lk, std::chrono::milliseconds(30));
            }
            continue;
        }

        auto now = std::chrono::steady_clock::now();
        double dtD = std::chrono::duration<double>(now - prev).count();
        prev = now;
        if (dtD > 0.05) dtD = 0.05;
        if (dtD < 0) dtD = 0;
        float dt = static_cast<float>(dtD);

        InputState input = SnapshotInput(app);
        bool loading = !app->loadDone.load();
        if (app->loadDone.load() && app->loadOk.load()) app->gameInited = true;
        if (app->gameInited && !loading) {
            app->game.Update(dt, input);
            app->game.Render(app->renderer);
        } else {
            std::string line;
            {
                std::lock_guard<std::mutex> sl(app->statusMu);
                line = app->statusLine;
            }
            if (app->loadDone.load() && !app->loadOk.load() && app->assetRoot.empty())
                line = "No game files found - place in /sdcard/XCOMEnforcer";
            app->renderer.DrawStatusScreen("X-COM ENFORCER", line, -1.0f);
        }
        // Present exactly once per frame (interval 0 = uncapped).
        xcom::XCom_SwapBuffers(app->renderer);

        fpsLogAccum += dtD;
        if (fpsLogAccum >= 5.0) {
            fpsLogAccum = 0;
            Logger::Inst().Log("fps", "uncapped fps=" + std::to_string(app->renderer.Fps()));
        }
    }
    return nullptr;
}

void OnNativeWindowCreated(ANativeActivity* activity, ANativeWindow* window) {
    (void)activity;
    AppState* app = gApp;
    if (!app || !window) return;
    int w = ANativeWindow_getWidth(window);
    int h = ANativeWindow_getHeight(window);
    Logger::Inst().Log("main", "onNativeWindowCreated " + std::to_string(w) + "x" + std::to_string(h));
    {
        std::lock_guard<std::mutex> lk(app->mu);
        app->window = window;
        app->pendingW = w;
        app->pendingH = h;
        app->windowPending = true;
        app->windowReleased = false;
    }
    {
        std::lock_guard<std::mutex> il(app->inputMu);
        app->pendingTouchW = w;
        app->pendingTouchH = h;
        app->touchW = w;
        app->touchH = h;
    }
    app->cv.notify_all();
}

void OnNativeWindowDestroyed(ANativeActivity* activity, ANativeWindow* window) {
    (void)activity; (void)window;
    AppState* app = gApp;
    if (!app) return;
    Logger::Inst().Log("main", "onNativeWindowDestroyed");
    std::unique_lock<std::mutex> lk(app->mu);
    app->window = nullptr;
    app->windowPending = false;
    if (!app->threadStarted || !app->eglOwned) {
        lk.unlock();
        app->cv.notify_all();
        return;
    }
    app->windowDestroyPending = true;
    app->windowReleased = false;
    app->cv.notify_all();
    app->cv.wait(lk, [&] { return app->windowReleased || app->destroyed; });
}

void OnNativeWindowResized(ANativeActivity* activity, ANativeWindow* window) {
    (void)activity;
    AppState* app = gApp;
    if (!app || !window) return;
    int w = ANativeWindow_getWidth(window);
    int h = ANativeWindow_getHeight(window);
    std::lock_guard<std::mutex> il(app->inputMu);
    app->pendingTouchW = w;
    app->pendingTouchH = h;
    app->cv.notify_all();
}

void OnNativeWindowRedrawNeeded(ANativeActivity* activity, ANativeWindow* window) {
    (void)activity; (void)window;
}

int32_t OnInputEvent(ANativeActivity* activity, AInputEvent* event) {
    (void)activity;
    AppState* app = gApp;
    if (!app) return 0;
    int32_t type = AInputEvent_getType(event);
    if (type == AINPUT_EVENT_TYPE_MOTION) {
        int32_t action = AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK;
        size_t pointerCount = AMotionEvent_getPointerCount(event);
        std::lock_guard<std::mutex> il(app->inputMu);
        for (size_t i = 0; i < pointerCount; ++i) {
            int32_t pid = AMotionEvent_getPointerId(event, i);
            float x = AMotionEvent_getX(event, i);
            float y = AMotionEvent_getY(event, i);
            int32_t act = action;
            if (action == AMOTION_EVENT_ACTION_POINTER_DOWN ||
                action == AMOTION_EVENT_ACTION_POINTER_UP) {
                int idx = (AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK)
                          >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
                if (static_cast<int>(i) != idx && act != AMOTION_EVENT_ACTION_MOVE) continue;
            }
            if (act == AMOTION_EVENT_ACTION_MOVE) {
                ProcessTouchLocked(app, AMOTION_EVENT_ACTION_MOVE, pid, x, y);
            } else {
                ProcessTouchLocked(app, act, pid, x, y);
            }
        }
        return 1;
    }
    if (type == AINPUT_EVENT_TYPE_KEY) {
        int32_t code = AKeyEvent_getKeyCode(event);
        int32_t act = AKeyEvent_getAction(event);
        bool down = act == AKEY_EVENT_ACTION_DOWN;
        std::lock_guard<std::mutex> il(app->inputMu);
        if (code == AKEYCODE_BUTTON_A || code == AKEYCODE_SPACE) app->jumpHeld = down;
        if (code == AKEYCODE_BUTTON_R1) app->fireHeld = down;
        if (code == AKEYCODE_BUTTON_L1) app->altHeld = down;
        if (code == AKEYCODE_BUTTON_THUMBL || code == AKEYCODE_SHIFT_LEFT) app->sprintKeyHeld = down;
        if (down && code == AKEYCODE_BUTTON_X) app->weaponNextPulse = true;
        if (down && code == AKEYCODE_BUTTON_Y) app->weaponPrevPulse = true;
        if (down && code == AKEYCODE_BUTTON_B) app->dodgePulse = true;
        if (down && (code == AKEYCODE_BUTTON_SELECT || code == AKEYCODE_ESCAPE)) app->pausePulse = true;
        if (down && code == AKEYCODE_BUTTON_START) app->pausePulse = true;
        if (down && code == AKEYCODE_H) app->hintPulse = true;
        if (down && code == AKEYCODE_F) app->ffPulse = true;
        if (down && code == AKEYCODE_TAB) { app->autoFireOpt = !app->autoFireOpt; app->autoTogglePulse = true; }
        if (down && code >= AKEYCODE_1 && code <= AKEYCODE_5) app->weaponSelectPulse = code - AKEYCODE_1;
        if (down && code == AKEYCODE_P) app->pausePulse = true;
        return 1;
    }
    return 0;
}

void OnStart(ANativeActivity* activity) {
    (void)activity;
    if (gApp) gApp->paused.store(false);
}
void OnResume(ANativeActivity* activity) {
    (void)activity;
    if (gApp) { gApp->paused.store(false); gApp->cv.notify_all(); }
}
void OnPause(ANativeActivity* activity) {
    (void)activity;
    if (gApp) gApp->paused.store(true);
}
void OnStop(ANativeActivity* activity) {
    (void)activity;
    if (gApp) gApp->paused.store(true);
}
void OnDestroy(ANativeActivity* activity) {
    (void)activity;
    AppState* app = gApp;
    if (!app) return;
    Logger::Inst().Log("main", "onDestroy");
    {
        std::lock_guard<std::mutex> lk(app->mu);
        app->destroyed = true;
    }
    app->cv.notify_all();
    if (app->threadStarted) {
        pthread_join(app->thread, nullptr);
        app->threadStarted = false;
    }
    if (app->loadThreadStarted) {
        pthread_join(app->loadThread, nullptr);
        app->loadThreadStarted = false;
    }
    app->game.Shutdown();
    app->renderer.Shutdown();
    Logger::Inst().Log("main", "onDestroy complete");
}
void OnContentRectChanged(ANativeActivity* activity, const ARect* rect) {
    (void)activity; (void)rect;
}
void OnConfigurationChanged(ANativeActivity* activity) {
    (void)activity;
}
void OnLowMemory(ANativeActivity* activity) {
    (void)activity;
    Logger::Inst().Log("main", "onLowMemory");
}
void OnWindowFocusChanged(ANativeActivity* activity, int focused) {
    (void)activity;
    Logger::Inst().Log("main", focused ? "window focus gained" : "window focus lost");
}
// AInputQueue looper callback: forwards each AInputEvent to OnInputEvent.
// Runs on the Java main thread's Looper.
static int InputQueueCallback(int fd, int events, void* data) {
    (void)fd; (void)events;
    auto* queue = static_cast<AInputQueue*>(data);
    AInputEvent* event = nullptr;
    while (AInputQueue_getEvent(queue, &event) >= 0) {
        if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION ||
            AInputEvent_getType(event) == AINPUT_EVENT_TYPE_KEY) {
            OnInputEvent(nullptr, event);
        }
        AInputQueue_finishEvent(queue, event, 0);
    }
    return 1;
}

void OnInputQueueCreated(ANativeActivity* activity, AInputQueue* queue) {
    (void)activity;
    if (queue) {
        AInputQueue_attachLooper(queue, ALooper_forThread(), 0, InputQueueCallback, queue);
    }
}
void OnInputQueueDestroyed(ANativeActivity* activity, AInputQueue* queue) {
    (void)activity; (void)queue;
}

} // namespace

extern "C" void ANativeActivity_onCreate(ANativeActivity* activity, void* savedState, size_t savedStateSize) {
    (void)savedState; (void)savedStateSize;
    ANativeActivityCallbacks* cb = activity->callbacks;
    cb->onStart = OnStart;
    cb->onResume = OnResume;
    cb->onPause = OnPause;
    cb->onStop = OnStop;
    cb->onDestroy = OnDestroy;
    cb->onWindowFocusChanged = OnWindowFocusChanged;
    cb->onNativeWindowCreated = OnNativeWindowCreated;
    cb->onNativeWindowResized = OnNativeWindowResized;
    cb->onNativeWindowRedrawNeeded = OnNativeWindowRedrawNeeded;
    cb->onNativeWindowDestroyed = OnNativeWindowDestroyed;
    cb->onConfigurationChanged = OnConfigurationChanged;
    cb->onLowMemory = OnLowMemory;
    cb->onInputQueueCreated = OnInputQueueCreated;
    cb->onInputQueueDestroyed = OnInputQueueDestroyed;
    cb->onContentRectChanged = OnContentRectChanged;

    auto* app = new AppState();
    app->activity = activity;
    gApp = app;

    // Log path: external files dir / crash_log.txt (fallback: known path).
    {
        std::string dir = "/sdcard/Android/data/com.xcom.enforcer/files";
        JNIEnv* env = nullptr;
        JavaVM* vm = activity->vm;
        if (vm && vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
            jclass actCls = env->FindClass("android/app/NativeActivity");
            jmethodID getExt = env->GetMethodID(actCls, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;");
            if (getExt) {
                jobject fdir = env->CallObjectMethod(activity->clazz, getExt, nullptr);
                if (fdir) {
                    jclass fileCls = env->FindClass("java/io/File");
                    jmethodID getPath = env->GetMethodID(fileCls, "getPath", "()Ljava/lang/String;");
                    auto jstr = static_cast<jstring>(env->CallObjectMethod(fdir, getPath));
                    if (jstr) {
                        const char* s = env->GetStringUTFChars(jstr, nullptr);
                        dir = s;
                        env->ReleaseStringUTFChars(jstr, s);
                    }
                }
            }
        }
        app->logPath = dir + "/crash_log.txt";
        Logger::Inst().Init(app->logPath);
    }
    InstallCrashHandler();
    Logger::Inst().Log("main", "ANativeActivity_onCreate done - starting render thread");

    // ABI + memory diagnostics.
    {
#if defined(__aarch64__)
        const char* abi = "arm64-v8a";
#elif defined(__arm__)
        const char* abi = "armeabi-v7a";
#elif defined(__x86_64__)
        const char* abi = "x86_64";
#elif defined(__i386__)
        const char* abi = "x86";
#else
        const char* abi = "unknown";
#endif
        Logger::Inst().Log("main", std::string("ABI=") + abi + " sizeof(void*)=" +
                                     std::to_string(sizeof(void*)) +
                                     " sizeof(size_t)=" + std::to_string(sizeof(size_t)));
    }

    // Preferred refresh-rate mode is requested from MainActivity.java via
    // WindowManager.LayoutParams.preferredDisplayModeId.

    // Asset root: auto-detect (Limrun/ADB pushed files bypass picker).
    // Synchronous stat checks only; heavy file parsing runs later on the
    // loading thread while the render thread shows the status screen.
    std::string assetSearchLog;
    app->assetRoot = ResolveAssetRoot(activity, &assetSearchLog);
    std::string savedUri = ReadSavedTreeUri();
    if (app->assetRoot.empty()) {
        std::string msg = "No game files found.\n";
        if (!savedUri.empty()) msg += "Selected: " + savedUri + "\n";
        msg += assetSearchLog;
        msg += "Tap SELECT GAME DATA FOLDER.\nPresets: /sdcard/XCOMEnforcer, /sdcard/Download";
        SetStatusLine(app, msg);
    } else {
        SetStatusLine(app, "Searching for X-COM Enforcer files");
    }

    // Start the uncapped render/game loop on its own thread and return so the
    // Java main thread can deliver window/input callbacks.
    if (pthread_create(&app->thread, nullptr, RenderThreadMain, app) == 0) {
        app->threadStarted = true;
        Logger::Inst().Log("main", "render thread created");
    } else {
        Logger::Inst().Log("main", "failed to start render thread");
    }
    Logger::Inst().Log("main", "ANativeActivity_onCreate returning");
}
