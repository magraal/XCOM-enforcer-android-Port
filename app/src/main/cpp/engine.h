#pragma once

#include <cstdint>
#include <cstddef>
#include <cmath>
#include <ctime>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <mutex>
#include <atomic>
#include <chrono>
#include <functional>

namespace xcom {

// ------------------------------------------------------------------ Logger
// Diagnostics always land in crash_log.txt in external app storage.
class Logger {
public:
    static Logger& Inst();
    void Init(const std::string& path);
    void Log(const char* tag, const std::string& msg);
    void SetWebSocketCallback(std::function<void(const std::string&)> cb) { wsCb_ = std::move(cb); }
private:
    std::string path_;
    std::mutex mutex_;
    std::function<void(const std::string&)> wsCb_;
};

// --------------------------------------------------------------- ByteReader
// All multi-byte reads go through memcpy helpers: never cast raw buffers to
// uint32_t*/float* (unaligned SIGBUS on 32-bit ARM).
inline uint32_t ReadU32LE(const uint8_t* p) {
    uint32_t v = 0;
    __builtin_memcpy(&v, p, 4);
    return v;
}
inline int32_t ReadI32LE(const uint8_t* p) {
    int32_t v = 0;
    __builtin_memcpy(&v, p, 4);
    return v;
}
inline float ReadF32LE(const uint8_t* p) {
    float v = 0.0f;
    __builtin_memcpy(&v, p, 4);
    return v;
}
inline uint16_t ReadU16LE(const uint8_t* p) {
    uint16_t v = 0;
    __builtin_memcpy(&v, p, 2);
    return v;
}
inline int16_t ReadI16LE(const uint8_t* p) {
    int16_t v = 0;
    __builtin_memcpy(&v, p, 2);
    return v;
}

class ByteReader {
public:
    ByteReader(const uint8_t* data, size_t size) : data_(data), size_(size), off_(0) {}
    size_t Pos() const { return off_; }
    size_t Remaining() const { return off_ <= size_ ? size_ - off_ : 0; }
    bool Eof() const { return off_ >= size_; }
    const uint8_t* Data() const { return data_; }

    uint8_t U8() {
        if (off_ + 1 > size_) return 0;
        return data_[off_++];
    }
    uint16_t U16() {
        if (off_ + 2 > size_) return 0;
        uint16_t v = ReadU16LE(data_ + off_);
        off_ += 2;
        return v;
    }
    uint32_t U32() {
        if (off_ + 4 > size_) return 0;
        uint32_t v = ReadU32LE(data_ + off_);
        off_ += 4;
        return v;
    }
    int32_t I32() {
        if (off_ + 4 > size_) return 0;
        int32_t v = ReadI32LE(data_ + off_);
        off_ += 4;
        return v;
    }
    float F32() {
        if (off_ + 4 > size_) return 0.0f;
        float v = ReadF32LE(data_ + off_);
        off_ += 4;
        return v;
    }
    // UE1 compact int: first byte bits0-5 data, bit 0x40 continuation,
    // bit 0x80 sign; continuation bytes carry 7 data bits, flag bit 0x80.
    int32_t CompactInt() {
        if (off_ >= size_) return 0;
        uint32_t b = data_[off_++];
        int32_t val = static_cast<int32_t>(b & 0x3Fu);
        bool neg = (b & 0x80u) != 0;
        if (b & 0x40u) {
            int shift = 6;
            while (off_ < size_) {
                uint32_t cb = data_[off_++];
                val |= static_cast<int32_t>((cb & 0x7Fu) << shift);
                shift += 7;
                if (!(cb & 0x80u)) break;
                if (shift > 34) break;
            }
        }
        return neg ? -val : val;
    }
    void Skip(size_t n) { off_ = (off_ + n <= size_) ? off_ + n : size_; }
    void Seek(size_t n) { off_ = (n <= size_) ? n : size_; }

private:
    const uint8_t* data_;
    size_t size_;
    size_t off_;
};

// --------------------------------------------------------------- Math types
struct Vec3 {
    float x = 0, y = 0, z = 0;
    Vec3() = default;
    Vec3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    Vec3& operator+=(const Vec3& o) { x += o.x; y += o.y; z += o.z; return *this; }
    Vec3& operator-=(const Vec3& o) { x -= o.x; y -= o.y; z -= o.z; return *this; }
    float Length() const;
    Vec3 Normalized() const;
};
float Dot(const Vec3& a, const Vec3& b);
Vec3 Cross(const Vec3& a, const Vec3& b);

struct Mat4 {
    float m[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    static Mat4 Identity();
    static Mat4 Perspective(float fovYRad, float aspect, float nearZ, float farZ);
    static Mat4 LookAt(const Vec3& eye, const Vec3& center, const Vec3& up);
    static Mat4 Translation(const Vec3& t);
    static Mat4 RotationY(float rad);
    static Mat4 RotationX(float rad);
    Mat4 operator*(const Mat4& o) const;
};

// ------------------------------------------------------------- Package file
struct ImportEntry {
    int32_t classPackageNameIdx = 0;
    int32_t classNameIdx = 0;
    int32_t packageObjectIndex = 0;
    int32_t objectNameIdx = 0;
};

struct ExportEntry {
    int32_t classObjIdx = 0;
    int32_t superObjIdx = 0;
    int32_t outerObjIdx = 0;
    int32_t f0 = 0, f1 = 0, f2 = 0;
    int32_t nameIdx = 0;
    int32_t nameNum = 0;
    int32_t f3 = 0;
    int32_t flags2 = 0;
    int32_t f4 = 0;
    int32_t serialSize = 0;
    int32_t serialOffset = 0;
};

class Package {
public:
    bool Load(const std::string& path);
    const std::vector<uint8_t>& Data() const { return data_; }
    std::string Name(int32_t idx) const;
    int32_t FindNameIndex(const std::string& name) const;
    std::string ObjectName(int32_t objIdx) const;
    std::string ObjectClass(int32_t objIdx) const;
    bool IsExport(int32_t objIdx) const { return objIdx > 0 && objIdx <= static_cast<int32_t>(exports_.size()); }
    const ExportEntry& Export(int32_t objIdx) const { return exports_[static_cast<size_t>(objIdx - 1)]; }
    int32_t ExportCount() const { return static_cast<int32_t>(exports_.size()); }
    int32_t ImportCount() const { return static_cast<int32_t>(imports_.size()); }
    const ImportEntry& Import(int32_t objIdx) const { return imports_[static_cast<size_t>(-objIdx - 1)]; }
    std::string Path() const { return path_; }
    std::string PackageName() const { return packageName_; }
    uint32_t Version() const { return version_; }

    // Extract actors of a class by simple Location scan + class match.
    struct ActorInfo {
        std::string className;
        std::string name;
        Vec3 location;
        bool hasLocation = false;
        int32_t brightness = 255; // Light only
        int32_t hue = 0;
        int32_t radius = 64;
    };
    std::vector<ActorInfo> ExtractActors();
    bool FindObjectByName(const std::string& name, int32_t& outObjIdx) const;

private:
    std::vector<uint8_t> data_;
    std::vector<std::string> names_;
    std::vector<ImportEntry> imports_;
    std::vector<ExportEntry> exports_;
    uint32_t version_ = 0;
    std::string path_;
    std::string packageName_;
};

// --------------------------------------------------------------- Textures
struct TextureImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba; // RGBA8888, top row first
    bool valid = false;
};

bool DecodeDXT1(const uint8_t* src, size_t srcSize, int w, int h, std::vector<uint8_t>& out);
bool DecodeDXT3(const uint8_t* src, size_t srcSize, int w, int h, std::vector<uint8_t>& out);
bool DecodeDXT5(const uint8_t* src, size_t srcSize, int w, int h, std::vector<uint8_t>& out);
bool DecodeP8(const uint8_t* src, size_t srcSize, int w, int h,
              const uint8_t* paletteRGBA, std::vector<uint8_t>& out);
// Verified UE1 texture decode (Enforcer layout): tagged FPropertyTag list
// (USize/VSize/UBits/VBits/Palette/bMasked), then mip records
//   [u32 absOffsetOfWidthField][compact size][P8 data][u32 w][u32 h][u8 ub][u8 vb]
// chained down to 1x1, with pixels resolved through the Palette export of
// the same package.
bool DecodeTextureFromPackage(const Package& pkg, int32_t exportIdx, TextureImage& out);

// ------------------------------------------------------------------- Audio
class AudioEngine {
public:
    bool Init();
    void Shutdown();
    // Play a WAV (RIFF) blob through OpenSLES. Non-blocking fire-and-forget.
    void PlayWav(const std::vector<uint8_t>& wavData);
    // Play an OGG file path (music) via OpenSLES buffer queue decoded by
    // the platform media extractor is out of scope for the NDK-only link
    // set; music OGGs are detected and logged, WAVs fully play.
    void PlayMusicFile(const std::string& path);
    bool IsInitialized() const { return ready_; }
private:
    bool ready_ = false;
    void* engine_ = nullptr;
    void* outputMix_ = nullptr;
    std::mutex mutex_;
    struct Player {
        void* obj = nullptr;
        void* playIface = nullptr;
        void* bufferQueue = nullptr;
        std::vector<uint8_t> pcm;
        uint32_t sampleRate = 22050;
        uint16_t channels = 1;
        uint16_t bits = 16;
    };
    std::vector<std::unique_ptr<Player>> players_;
    void CleanupPlayer(Player* p);
};

// ------------------------------------------------------------------ Camera
struct Camera {
    Vec3 pos{0, 0, 0};
    float yaw = 0.0f;    // radians, around Z (UE1: X forward, Y right, Z up)
    float pitch = 0.0f;  // radians
    float roll = 0.0f;
    float fovY = 1.5f;   // ~86 deg vertical feeling for third person
    Vec3 Forward() const;
    Vec3 Right() const;
    Vec3 Up() const;
    Mat4 ViewMatrix() const;
};

// --------------------------------------------------------------- Renderer
// Presents one rendered frame (defined in game.cpp, called from main.cpp).
// Returns false (and logs the EGL error) when the swap failed.
bool XCom_SwapBuffers(struct Renderer& renderer);

struct Renderer {
    // EGL/GLES state kept opaque here; implemented in game.cpp.
    void* native = nullptr;
    bool Init(void* window);
    void Shutdown();
    void Resize(int w, int h);
    void RenderFrame(const Camera& cam);
    // Draw the startup status screen (dark-blue background, panel, text,
    // progress bar) using the HUD program. progress in [0,1]; a negative
    // value means "indeterminate" and animates a moving bar. Safe to call
    // whenever the HUD program exists.
    void DrawStatusScreen(const std::string& title, const std::string& line, float progress);
    bool IsReady() const;
    double Fps() const;
    int Width() const;
    int Height() const;
};

// ------------------------------------------------------------------- Input
struct InputState {
    // Left stick: -1..1 (analog, 360 degree)
    float moveX = 0, moveY = 0;
    bool sprint = false; // stick pushed to the outer edge
    // Aim delta in radians accumulated since the last frame (touch drag).
    float aimX = 0, aimY = 0;
    bool fire = false;       // main trigger held
    bool altFire = false;    // strong/slow shot held
    bool jump = false;       // jump / jumpjet held (hold in air to thrust)
    bool dodge = false;      // edge pulse: somersault in move direction
    bool hint = false;       // edge pulse: show arrow to nearest enemy
    bool fastForward = false; // edge pulse: speed the game up briefly
    bool pauseToggle = false; // edge pulse: pause / resume
    bool autoFire = false;   // level: Auto-Fire option is on (game), or held while tapping
    bool autoFireToggle = false; // edge pulse: flip the Auto-Fire option
    bool special = false;
    bool weaponPrev = false; // edge-detected in game layer
    bool weaponNext = false;
    int weaponSelect = -1;   // -1 none, else tap a weapon pip 0..4
    // Touch visuals for the HUD (pixels, screen space).
    bool stickActive = false;
    float stickBaseX = 0, stickBaseY = 0; // where the left thumb landed
    float stickKnobX = 0, stickKnobY = 0; // current knob centre
    bool firePressed = false, altPressed = false, jumpPressed = false;
    bool dodgePressed = false, hintPressed = false, ffPressed = false;
    bool pausePressed = false, autoPressed = false;
    // Touch points in pixels, for HUD hit-testing in native layer.
    struct Touch { int id = -1; float x = 0, y = 0; };
    std::vector<Touch> touches;
};

// On-screen touch control layout, in pixels. One definition shared by the
// touch hit-test (main.cpp) and the button drawing (game.cpp) so the two
// can never drift apart. Positions suit landscape phones: a big Fire
// button at the bottom-right corner, Jump to its left, Alt-Fire above it,
// Dodge above Jump, Auto-Fire left of Dodge, and Pause / Fast-Forward /
// Hint in a row at the top-right.
struct TouchLayout {
    float W = 0, H = 0;
    float stickR = 120.0f;
    float fireX = 0, fireY = 0, fireR = 70.0f;
    float altX = 0, altY = 0, altR = 55.0f;
    float jumpX = 0, jumpY = 0, jumpR = 55.0f;
    float dodgeX = 0, dodgeY = 0, dodgeR = 50.0f;
    float autoX = 0, autoY = 0, autoR = 44.0f;
    float pauseX = 0, pauseY = 0, pauseR = 40.0f;
    float ffX = 0, ffY = 0, ffR = 42.0f;
    float hintX = 0, hintY = 0, hintR = 42.0f;
};
inline TouchLayout ComputeTouchLayout(float W, float H) {
    TouchLayout L;
    L.W = W; L.H = H;
    const float u = H > 0 ? H : 1080.0f;
    const float m = 0.035f * u; // edge margin
    L.stickR = u * 0.17f;
    if (L.stickR < 90.0f) L.stickR = 90.0f;
    if (L.stickR > 175.0f) L.stickR = 175.0f;
    L.fireR = 0.085f * u;
    L.fireX = W - m - L.fireR;
    L.fireY = H - m - L.fireR;
    L.jumpR = 0.062f * u;
    L.jumpX = L.fireX - L.fireR - L.jumpR - 0.028f * u;
    L.jumpY = L.fireY + 0.012f * u;
    L.altR = 0.062f * u;
    L.altX = L.fireX;
    L.altY = L.fireY - L.fireR - L.altR - 0.032f * u;
    L.dodgeR = 0.056f * u;
    L.dodgeX = L.jumpX;
    L.dodgeY = L.jumpY - L.jumpR - L.dodgeR - 0.032f * u;
    L.autoR = 0.048f * u;
    L.autoX = L.dodgeX - L.dodgeR - L.autoR - 0.026f * u;
    L.autoY = L.dodgeY;
    const float topY = m + 0.05f * u;
    L.pauseR = 0.040f * u;
    L.pauseX = W - m - L.pauseR;
    L.pauseY = topY;
    L.ffR = 0.044f * u;
    L.ffX = L.pauseX - L.pauseR - L.ffR - 0.022f * u;
    L.ffY = topY;
    L.hintR = 0.044f * u;
    L.hintX = L.ffX - L.ffR - L.hintR - 0.022f * u;
    L.hintY = topY;
    return L;
}

// ------------------------------------------------------------------ Mesh data (UMesh/ULodMesh)
struct MeshData {
    int vertexCount = 0;
    int frameCount = 1;
    std::vector<uint32_t> packedVerts; // frameCount * vertexCount
    Vec3 meshScale{1, 1, 1};
    Vec3 meshOrigin{0, 0, 0};
    int32_t rotOrigin[3] = {0, 0, 0};
    struct Wedge { uint16_t iVertex = 0; float u = 0, v = 0; };
    std::vector<Wedge> wedges;
    struct Face { uint16_t w[3] = {0, 0, 0}; int materialIndex = 0; };
    std::vector<Face> faces;
    struct Mat { uint32_t polyFlags = 0; int textureIndex = 0; };
    std::vector<Mat> materials;
    std::vector<int32_t> textureObjs; // object indices into owning package
    std::string packagePath;
    bool valid = false;
};

// -------------------------------------------------------------------- Game
struct Enemy {
    Vec3 pos;
    Vec3 vel;
    float yaw = 0;
    float health = 100;
    float maxHealth = 100;
    float radius = 32;
    float height = 72;
    bool alive = true;
    float attackCooldown = 0;
    float wanderTimer = 0;
    Vec3 wanderDir{1, 0, 0};
    std::string kind; // "Sectoid", "Snakeman", "Drone", ...
};

struct Projectile {
    Vec3 pos;
    Vec3 vel;
    float life = 0;
    float damage = 10;
    bool fromPlayer = true;
    int32_t meshIdx = 0;
};

struct Pickup {
    Vec3 pos;
    int type = 0; // 0 health, 1 shield, 2 datapoints, 3 ammo
    float amount = 0;
    bool alive = true;
    float bobPhase = 0;
};

struct PowerUp {
    Vec3 pos;
    int type = 0; // 0 invulnerability, 1 rapid fire, 2 double damage
    float duration = 0;
    bool alive = true;
};

struct MapGeometry {
    // World-space triangles built from FBSP Polys.
    struct Vert {
        float x, y, z;
        float u, v;
        float nx, ny, nz;
        int32_t texObjIdx = 0;
    };
    struct Batch {
        int32_t texObjIdx = 0;
        uint32_t polyFlags = 0; // Unreal PolyFlags for this surface (PF_Masked etc.)
        uint32_t vertBase = 0; // lowest vertex index in this draw; indices16 are rebased to it
        uint32_t indexOffset = 0; // first index in MapGeometry::indices16
        uint32_t indexCount = 0;
    };
    std::vector<Vert> verts;
    std::vector<uint32_t> indices;
    std::vector<uint16_t> indices16; // GLES2 draw indices (valid when verts <= 65535)
    std::vector<Batch> batches;
    Vec3 boundsMin{0, 0, 0}, boundsMax{0, 0, 0};
    bool valid = false;
};

class Game {
public:
    bool Init(const std::string& assetRoot);
    // Optional progress callback, invoked on the loading thread with a
    // short human-readable status line (for the startup status screen).
    void SetProgressCallback(std::function<void(const std::string&)> cb) { progressCb_ = std::move(cb); }
    void ReportProgress(const std::string& msg);
    void Shutdown();
    void Update(float dt, const InputState& input);
    void Render(Renderer& renderer);
    bool IsLoaded() const { return failed_.empty(); }
    std::string FailureReason() const { return failed_; }
    const MapGeometry& Geometry() const { return geometry_; }
    int MapIndex() const { return mapIndex_; }
    void NextMap();
    void PrevMap();

    // Player state (public for HUD/debug)
    Vec3 playerPos{0, 0, 0};
    Vec3 playerVel{0, 0, 0};
    float playerYaw = 0;
    float playerPitch = 0;
    float health = 100;
    float shield = 0;
    float maxHealth = 100;
    float maxShield = 100;
    int32_t score = 0;
    int32_t dataPoints = 0;
    int32_t kills = 0;
    int32_t killStreak = 0;
    int weaponIndex = 0;
    float fireCooldown = 0;
    float invulnTimer = 0;
    float rapidFireTimer = 0;
    float doubleDamageTimer = 0;
    bool grounded = false;
    bool paused = false;        // touch Pause button; Update still renders
    bool autoFireOn = false;    // touch Auto-Fire option toggle
    bool sprinting = false;     // stick at edge this frame
    bool hintShown = false;     // hint arrow visible this frame
    bool dodgeActive = false;   // somersault roll in progress
    float dodgeTimer_ = 0.0f;
    float gameSpeed_ = 1.0f;    // fast-forward multiplier, decays back to 1
    float hintTimer_ = 0.0f;
    InputState lastInput_;      // last frame input, for HUD button states

private:
    std::string assetRoot_;
    std::string failed_;
    std::function<void(const std::string&)> progressCb_;
    std::vector<std::string> mapFiles_;
    int mapIndex_ = 0;
    std::unique_ptr<Package> mapPackage_;
    MapGeometry geometry_;
    std::vector<Enemy> enemies_;
    std::vector<Projectile> projectiles_;
    std::vector<Pickup> pickups_;
    std::vector<PowerUp> powerups_;
    std::vector<Vec3> pathNodes_;
    std::vector<Vec3> spawnPoints_;
    Camera camera_;
    bool cameraInit_ = false;
    float spawnTimer_ = 0;
    float elapsed_ = 0;

    bool LoadMap(const std::string& path);
    void BuildGeometry();
    void BuildModelGeometry(Package& pkg, std::map<int64_t, std::vector<uint32_t>>& perTex,
                            float& minX, float& minY, float& minZ,
                            float& maxX, float& maxY, float& maxZ,
                            bool bigOnly, int& bigPolys);
    void SpawnInitialEnemies();
    void SpawnEnemyAt(const Vec3& p, const std::string& kind);
    bool TraceGround(const Vec3& pos, float& outZ) const;
    bool CollideCircle(Vec3& pos, float radius) const;
    void FireWeapon();
    void UpdateEnemies(float dt);
    void UpdateProjectiles(float dt);
    void UpdatePickups(float dt);
    void RespawnPlayer();
    TextureImage LoadTextureByImport(int32_t objIdx);
    Package* GetMeshPackage(const std::string& path);
    bool LoadMesh(const std::string& packagePath, const std::string& meshName, MeshData& out);
    MeshData* GetMesh(const std::string& packagePath, const std::string& meshName);
    TextureImage LoadMeshTexture(const std::string& packagePath, int32_t objIdx);
    std::map<int32_t, TextureImage> textureCache_;
    std::map<std::string, std::string> textureFileIndex_; // lower name -> file path
    std::map<std::string, std::unique_ptr<Package>> texPackages_; // loaded .utx cache
    std::map<std::string, std::unique_ptr<Package>> meshPackages_; // loaded .u cache for meshes
    std::map<std::string, MeshData> meshCache_; // key: packagePath|meshName
    std::map<std::string, TextureImage> meshTextureCache_; // key: packagePath|objIdx
    // Packages named as groups in the current map's import list (lowercase
    // outer names after the short-name step). The last-resort name scan
    // only opens these, never the whole index.
    std::vector<std::string> importGroupKeys_;
    std::vector<TextureImage> batchTextures_; // parallel to geometry_.batches
    int glEpoch_ = -1;
    void IndexTextures();
    AudioEngine audio_;
};

} // namespace xcom
