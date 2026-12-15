#include "engine.h"
#include <android/log.h>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cinttypes>
#include <unistd.h>

namespace xcom {

Logger& Logger::Inst() {
    static Logger inst;
    return inst;
}

void Logger::Init(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    path_ = path;
    __android_log_print(ANDROID_LOG_INFO, "XCOM_PORT", "crash_log opened for %s", path_.c_str());
    FILE* f = std::fopen(path_.c_str(), "a");
    if (f) {
        std::fprintf(f, "[log-init] crash_log opened for %s\n", path_.c_str());
        std::fflush(f);
        ::fsync(::fileno(f));
        std::fclose(f);
    } else {
        __android_log_print(ANDROID_LOG_ERROR, "XCOM_PORT", "cannot open crash_log %s", path_.c_str());
    }
}

void Logger::Log(const char* tag, const std::string& msg) {
    std::string line;
    char buf[1024];
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
    line += "[";
    line += buf;
    line += "] [";
    line += tag ? tag : "xcom";
    line += "] ";
    line += msg;
    line += "\n";
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // logcat first under tag XCOM_PORT, so a failure is visible even
        // when the file cannot be opened. Errors get ERROR priority.
        const char* t = tag ? tag : "xcom";
        int prio = ANDROID_LOG_INFO;
        if (std::strcmp(t, "egl") == 0 || std::strcmp(t, "shader") == 0 ||
            std::strcmp(t, "crash") == 0 || std::strcmp(t, "main") == 0) {
            // main stays INFO unless the message reports a failure.
            if (std::strcmp(t, "main") != 0 ||
                msg.find("fail") != std::string::npos ||
                msg.find("error") != std::string::npos) prio = ANDROID_LOG_ERROR;
        }
        __android_log_print(prio, "XCOM_PORT", "[%s] %s", t, msg.c_str());
        if (!path_.empty()) {
            if (FILE* f = std::fopen(path_.c_str(), "a")) {
                std::fputs(line.c_str(), f);
                std::fflush(f);              // visible at once
                ::fsync(::fileno(f));        // survive a hard kill
                std::fclose(f);
            }
        }
    }
    if (wsCb_) {
        try { wsCb_(line); } catch (...) {}
    }
}

float Vec3::Length() const {
    return std::sqrt(x * x + y * y + z * z);
}

Vec3 Vec3::Normalized() const {
    float l = Length();
    if (l < 1e-6f) return {0, 0, 0};
    return {x / l, y / l, z / l};
}

float Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

Mat4 Mat4::Identity() {
    Mat4 r;
    return r;
}

Mat4 Mat4::Perspective(float fovYRad, float aspect, float nearZ, float farZ) {
    Mat4 r;
    for (auto& v : r.m) v = 0;
    float f = 1.0f / std::tan(fovYRad * 0.5f);
    r.m[0] = f / aspect;
    r.m[5] = f;
    r.m[10] = (farZ + nearZ) / (nearZ - farZ);
    r.m[11] = -1.0f;
    r.m[14] = (2.0f * farZ * nearZ) / (nearZ - farZ);
    return r;
}

Mat4 Mat4::Translation(const Vec3& t) {
    Mat4 r;
    r.m[12] = t.x; r.m[13] = t.y; r.m[14] = t.z;
    return r;
}

Mat4 Mat4::RotationY(float rad) {
    Mat4 r;
    float c = std::cos(rad), s = std::sin(rad);
    r.m[0] = c; r.m[2] = -s; r.m[8] = s; r.m[10] = c;
    return r;
}

Mat4 Mat4::RotationX(float rad) {
    Mat4 r;
    float c = std::cos(rad), s = std::sin(rad);
    r.m[5] = c; r.m[6] = s; r.m[9] = -s; r.m[10] = c;
    return r;
}

Mat4 Mat4::operator*(const Mat4& o) const {
    Mat4 r;
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0;
            for (int k = 0; k < 4; ++k) sum += m[k * 4 + row] * o.m[col * 4 + k];
            r.m[col * 4 + row] = sum;
        }
    }
    return r;
}

Mat4 Mat4::LookAt(const Vec3& eye, const Vec3& center, const Vec3& upIn) {
    Vec3 fwd = (center - eye).Normalized();
    Vec3 right = Cross(fwd, upIn).Normalized();
    Vec3 up = Cross(right, fwd);
    Mat4 r;
    r.m[0] = right.x;  r.m[1] = up.x;    r.m[2] = -fwd.x;  r.m[3] = 0;
    r.m[4] = right.y;  r.m[5] = up.y;    r.m[6] = -fwd.y;  r.m[7] = 0;
    r.m[8] = right.z;  r.m[9] = up.z;    r.m[10] = -fwd.z; r.m[11] = 0;
    r.m[12] = -Dot(right, eye);
    r.m[13] = -Dot(up, eye);
    r.m[14] = Dot(fwd, eye);
    r.m[15] = 1;
    return r;
}

Vec3 Camera::Forward() const {
    float cp = std::cos(pitch);
    return {std::cos(yaw) * cp, std::sin(yaw) * cp, std::sin(pitch)};
}

Vec3 Camera::Right() const {
    return Cross(Forward(), Vec3{0, 0, 1}).Normalized();
}

Vec3 Camera::Up() const {
    return Cross(Right(), Forward()).Normalized();
}

Mat4 Camera::ViewMatrix() const {
    return Mat4::LookAt(pos, pos + Forward(), Vec3{0, 0, 1});
}

// ------------------------------------------------------------------ Package

static bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); return false; }
    out.resize(static_cast<size_t>(sz));
    size_t rd = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return rd == out.size();
}

std::string Package::Name(int32_t idx) const {
    if (idx < 0 || idx >= static_cast<int32_t>(names_.size())) return "#bad";
    return names_[static_cast<size_t>(idx)];
}

std::string Package::ObjectName(int32_t objIdx) const {
    if (objIdx > 0) {
        if (objIdx <= static_cast<int32_t>(exports_.size()))
            return Name(exports_[static_cast<size_t>(objIdx - 1)].nameIdx);
        return "#export";
    }
    if (objIdx < 0) {
        int32_t ii = -objIdx - 1;
        if (ii < static_cast<int32_t>(imports_.size()))
            return Name(imports_[static_cast<size_t>(ii)].objectNameIdx);
        return "#import";
    }
    return "None";
}

std::string Package::ObjectClass(int32_t objIdx) const {
    if (objIdx == 0) return "None";
    int32_t clsIdx = 0;
    if (objIdx > 0) {
        if (objIdx > static_cast<int32_t>(exports_.size())) return "?";
        clsIdx = exports_[static_cast<size_t>(objIdx - 1)].classObjIdx;
    } else {
        int32_t ii = -objIdx - 1;
        if (ii >= static_cast<int32_t>(imports_.size())) return "?";
        clsIdx = imports_[static_cast<size_t>(ii)].classNameIdx;
        return Name(clsIdx);
    }
    return ObjectName(clsIdx);
}

bool Package::Load(const std::string& path) {
    path_ = path;
    // package name from file name without extension
    size_t slash = path.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    packageName_ = (dot == std::string::npos) ? base : base.substr(0, dot);

    if (!ReadWholeFile(path, data_)) {
        Logger::Inst().Log("package", "cannot read " + path);
        return false;
    }
    if (data_.size() < 64) {
        Logger::Inst().Log("package", "file too small: " + path);
        return false;
    }
    ByteReader hdr(data_.data(), data_.size());
    uint32_t tag = hdr.U32();
    uint32_t version = hdr.U32();
    uint32_t license = hdr.U32();
    (void)license;
    if (tag != 0x9e2a83c1u) {
        Logger::Inst().Log("package", "bad tag in " + path);
        return false;
    }
    int32_t nameCount = static_cast<int32_t>(hdr.U32());
    int32_t nameOffset = static_cast<int32_t>(hdr.U32());
    int32_t exportCount = static_cast<int32_t>(hdr.U32());
    int32_t exportOffset = static_cast<int32_t>(hdr.U32());
    int32_t importCount = static_cast<int32_t>(hdr.U32());
    int32_t importOffset = static_cast<int32_t>(hdr.U32());
    version_ = version;
    Logger::Inst().Log("package",
        "loaded " + packageName_ + " ver=" + std::to_string(version) +
        " names=" + std::to_string(nameCount) +
        " exports=" + std::to_string(exportCount) +
        " imports=" + std::to_string(importCount) +
        " size=" + std::to_string(data_.size()));

    if (nameOffset < 0 || static_cast<size_t>(nameOffset) >= data_.size()) return false;
    names_.reserve(static_cast<size_t>(std::max<int32_t>(nameCount, 0)));
    ByteReader nr(data_.data(), data_.size());
    nr.Seek(static_cast<size_t>(nameOffset));
    for (int32_t i = 0; i < nameCount; ++i) {
        if (nr.Eof()) break;
        uint8_t len = nr.U8();
        std::string s;
        if (len > 0) {
            size_t take = static_cast<size_t>(len - 1);
            if (nr.Pos() + take > data_.size()) break;
            s.assign(reinterpret_cast<const char*>(data_.data() + nr.Pos()), take);
            nr.Skip(take + 1); // string + NUL
            nr.Skip(4);        // flags
        } else {
            nr.Skip(4);
        }
        names_.push_back(s);
    }

    // Imports: cz pkgName, cz clsName, i32 pkgObjIdx, cz objName
    if (importOffset >= 0 && static_cast<size_t>(importOffset) < data_.size()) {
        ByteReader ir(data_.data(), data_.size());
        ir.Seek(static_cast<size_t>(importOffset));
        imports_.reserve(static_cast<size_t>(std::max<int32_t>(importCount, 0)));
        for (int32_t i = 0; i < importCount; ++i) {
            ImportEntry e;
            e.classPackageNameIdx = ir.CompactInt();
            e.classNameIdx = ir.CompactInt();
            e.packageObjectIndex = ir.I32();
            e.objectNameIdx = ir.CompactInt();
            imports_.push_back(e);
        }
    }

    // Exports: normally 13 compact ints per entry:
    //   class, super, outer, 0, 0, 0, nameIdx, nameNum, 0, flags2, f4, size, offset
    // Some packages (urbanfull.utx, LabFull.utx, Sounds/*.uax) store a
    // 12-int form for non-Package exports (the f2/nameIdx/... layout is
    // shifted by one zero field). Both forms are parsed adaptively: try 13
    // ints and accept when the result is plausible (nameIdx in range, serial
    // inside the file, next entry starts with a class object index byte);
    // otherwise fall back to the 12-int form.
    bool ok = false;
    if (exportOffset >= 0 && static_cast<size_t>(exportOffset) < data_.size()) {
        ByteReader er(data_.data(), data_.size());
        er.Seek(static_cast<size_t>(exportOffset));
        exports_.reserve(static_cast<size_t>(std::max<int32_t>(exportCount, 0)));
        auto plausible = [&](const ExportEntry& e, size_t nextPos) -> bool {
            if (e.nameIdx < 0 || static_cast<size_t>(e.nameIdx) >= names_.size()) return false;
            if (e.serialSize < 0 || e.serialOffset < 0) return false;
            if (static_cast<size_t>(e.serialOffset) > data_.size()) return false;
            if (static_cast<uint64_t>(e.serialOffset) + static_cast<uint64_t>(e.serialSize) >
                static_cast<uint64_t>(data_.size()) + 16) return false;
            (void)nextPos;
            return true;
        };
        int int13 = 0;
        for (int32_t i = 0; i < exportCount; ++i) {
            size_t startPos = er.Pos();
            ExportEntry e;
            e.classObjIdx = er.CompactInt();
            e.superObjIdx = er.CompactInt();
            e.outerObjIdx = er.CompactInt();
            e.f0 = er.CompactInt();
            e.f1 = er.CompactInt();
            e.f2 = er.CompactInt();
            e.nameIdx = er.CompactInt();
            e.nameNum = er.CompactInt();
            e.f3 = er.CompactInt();
            e.flags2 = er.CompactInt();
            e.f4 = er.CompactInt();
            e.serialSize = er.CompactInt();
            e.serialOffset = er.CompactInt();
            if (!plausible(e, er.Pos())) {
                er.Seek(startPos);
                int32_t v[12];
                for (int k = 0; k < 12; ++k) v[k] = er.CompactInt();
                e.classObjIdx = v[0];
                e.superObjIdx = v[1];
                e.outerObjIdx = v[2];
                e.f0 = v[3];
                e.f1 = v[4];
                e.f2 = v[5];
                e.nameIdx = v[5];
                e.nameNum = v[6];
                e.f3 = v[7];
                e.flags2 = v[8];
                e.f4 = v[9];
                e.serialSize = v[10];
                e.serialOffset = v[11];
            } else {
                ++int13;
            }
            exports_.push_back(e);
        }
        Logger::Inst().Log("package", "export table " + packageName_ + ": 13-int=" +
            std::to_string(int13) + " 12-int=" + std::to_string(exportCount - int13));
        ok = true;
    }
    if (!ok) {
        Logger::Inst().Log("package", "export table parse failed: " + path);
        return false;
    }
    return true;
}

bool Package::FindObjectByName(const std::string& name, int32_t& outObjIdx) const {
    for (int32_t i = 1; i <= static_cast<int32_t>(exports_.size()); ++i) {
        if (ObjectName(i) == name) { outObjIdx = i; return true; }
    }
    for (int32_t i = 1; i <= static_cast<int32_t>(imports_.size()); ++i) {
        if (ObjectName(-i) == name) { outObjIdx = -i; return true; }
    }
    return false;
}

int32_t Package::FindNameIndex(const std::string& name) const {
    for (size_t i = 0; i < names_.size(); ++i) {
        if (names_[i] == name) return static_cast<int32_t>(i);
    }
    return -1;
}

std::vector<Package::ActorInfo> Package::ExtractActors() {
    std::vector<ActorInfo> out;
    out.reserve(exports_.size());
    if (data_.empty()) return out;
    // Location property pattern: compact(nameIdx of "Location"), 0x3a
    // (struct, 12 bytes), compact(nameIdx of "Vector"), then 3 floats.
    // Name indices differ between packages, so resolve them from the name
    // table instead of hardcoding Map01's 07 3a 01.
    std::vector<uint8_t> locPat;
    auto pushCompact = [&locPat](int32_t v) {
        if (v < 0x40) {
            locPat.push_back(static_cast<uint8_t>(v));
        } else {
            locPat.push_back(static_cast<uint8_t>((v & 0x3F) | 0x40));
            locPat.push_back(static_cast<uint8_t>(v >> 6));
        }
    };
    int32_t locIdx = FindNameIndex("Location");
    int32_t vecIdx = FindNameIndex("Vector");
    if (locIdx >= 0 && vecIdx >= 0) {
        pushCompact(locIdx);
        locPat.push_back(0x3a);
        pushCompact(vecIdx);
    } else {
        locPat = {0x07, 0x3a, 0x01};
    }
    const size_t locLen = locPat.size();
    for (int32_t i = 1; i <= static_cast<int32_t>(exports_.size()); ++i) {
        const ExportEntry& e = exports_[static_cast<size_t>(i - 1)];
        if (e.serialSize <= 0 || e.serialOffset < 0) continue;
        if (static_cast<size_t>(e.serialOffset) + static_cast<size_t>(e.serialSize) > data_.size()) continue;
        std::string cls = ObjectClass(i);
        // Skip package-level sub-objects that are not actors.
        if (cls == "Model" || cls == "Polys" || cls == "Palette" || cls == "Texture" ||
            cls == "Sound" || cls == "Class" || cls == "Package" || cls == "Function" ||
            cls == "Mesh" || cls == "Material") {
            continue;
        }
        ActorInfo a;
        a.className = cls;
        a.name = ObjectName(i);
        const uint8_t* base = data_.data() + static_cast<size_t>(e.serialOffset);
        size_t sz = static_cast<size_t>(e.serialSize);
        // Verified on Light/PlayerStart/PathNode/Brush/AlienGenerator/ItemSpawner.
        for (size_t k = 0; k + locLen + 12 <= sz; ++k) {
            if (std::memcmp(base + k, locPat.data(), locLen) == 0) {
                float fx = ReadF32LE(base + k + locLen);
                float fy = ReadF32LE(base + k + locLen + 4);
                float fz = ReadF32LE(base + k + locLen + 8);
                if (std::abs(fx) < 50000.0f && std::abs(fy) < 50000.0f &&
                    std::abs(fz) < 50000.0f && (fx != 0.0f || fy != 0.0f || fz != 0.0f)) {
                    a.location = {fx, fy, fz};
                    a.hasLocation = true;
                    break;
                }
            }
        }
        // Light extras: bytes 81 05 05 01 06 06 1e 04 <brightness byte>
        // 06 0d <hue int16 LE> ... 1a 01 20 28 01 <radius byte> pattern from dump.
        if (cls == "Light") {
            for (size_t k = 0; k + 9 < sz; ++k) {
                if (base[k] == 0x1a && base[k + 2] == 0x20 && base[k + 3] == 0x28 && base[k + 4] == 0x01) {
                    a.radius = base[k + 5];
                    break;
                }
            }
            // brightness byte after "06 1e 04" sequence
            for (size_t k = 0; k + 8 < sz; ++k) {
                if (base[k] == 0x06 && base[k + 1] == 0x1e && base[k + 2] == 0x04) {
                    a.brightness = base[k + 3];
                    break;
                }
            }
        }
        if (a.hasLocation) out.push_back(a);
    }
    return out;
}

} // namespace xcom
