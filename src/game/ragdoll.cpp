// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.
// Ragdoll poses: each bone's local rotation (NiAVObject name +0x08, rotation +0x34, translation +0x58, children
// +0xA0 / count +0xA6) and its bhkRigidBody (get 0x00560BC0 / 0x00560C20, set 0x005610F0 / 0x00561150,
// velocities 0x005615D0 / 0x00561630). The bodies are what counts: the ragdoll puts the bones onto them every frame.

#include "game/ragdoll.h"
#include "game/addresses.h"
#include "game/game.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <map>
#include <vector>

#include "nvse/GameObjects.h"

namespace game
{
    namespace
    {
        constexpr uint32_t kName = 0x08, kRotate = 0x34, kWorldTranslate = 0x8C;

        bool Skip(const char* name)
        {
            for (const char* s : {"Finger", "Thumb", "Toe", "Nub", "Twist", "Pauldron", "Weapon", "Camera", "Penis", "Buttock",
                     "Tail", "Grab", "Breast", "Anus", "Vagina", "Clit", "Scrotum", "Labia", "Belly"})
                if (std::strstr(name, s))
                    return true;
            return false;
        }

        bool Wanted(const char* name)
        {
            static const char* const kBones[] = {"Bip01", "Bip01 Pelvis", "Bip01 Spine", "Bip01 Spine1", "Bip01 Spine2",
                "Bip01 Neck", "Bip01 Neck1", "Bip01 Head", "Bip01 L Clavicle", "Bip01 L UpperArm", "Bip01 L Forearm",
                "Bip01 L Hand", "Bip01 R Clavicle", "Bip01 R UpperArm", "Bip01 R Forearm", "Bip01 R Hand",
                "Bip01 L Thigh", "Bip01 L Calf", "Bip01 L Foot", "Bip01 R Thigh", "Bip01 R Calf", "Bip01 R Foot"};
            for (const char* s : kBones)
                if (std::strcmp(name, s) == 0)
                    return true;
            return false;
        }

        // the engine's own "is this a node" (NiObject vtable slot 3, GetAsNiNode): nodes have children, geometry not
        char* AsNode(char* object)
        {
            if (!object)
                return nullptr;
            void** vtbl = *reinterpret_cast<void***>(object);
            return vtbl ? reinterpret_cast<char*(__thiscall*)(char*)>(vtbl[3])(object) : nullptr;
        }

        void* BodyOf(char* bone);

        void Collect(char* object, int depth, std::vector<std::pair<std::string, char*>>& out, const std::string& piece = {})
        {
            char* node = AsNode(object);
            if (!node || depth > 48 || out.size() > 150)
                return;
            const char* name = *reinterpret_cast<const char* const*>(node + kName);
            if (name && std::strncmp(name, "Weapon", 6) == 0)
                return;
            std::string inPiece = piece;
            if (name && std::strncmp(name, "DismemberedLimb", 15) == 0)
                inPiece = std::string(name) + "/";
            if (name && *name && ((piece.empty() && std::strncmp(name, "Bip01", 5) == 0 && Wanted(name)) || BodyOf(node)))
                out.push_back({piece + name, node});
            char* const* children = *reinterpret_cast<char* const* const*>(node + layout::kNiNodeChildren);
            uint16_t slots = *reinterpret_cast<const uint16_t*>(node + layout::kNiNodeChildSlots);
            if (!children || slots > 512)
                return;
            for (uint16_t i = 0; i < slots; ++i)
                if (children[i])
                    Collect(children[i], depth + 1, out, inPiece);
        }

        std::vector<std::pair<std::string, char*>> Bones(TESObjectREFR* actor)
        {
            std::vector<std::pair<std::string, char*>> bones;
            char* root = actor ? reinterpret_cast<char*>(actor->GetNiNode()) : nullptr;
            if (!root)
                return bones;
            Collect(root, 0, bones);
            std::sort(bones.begin(), bones.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            bones.erase(std::unique(bones.begin(), bones.end(),
                [](const auto& a, const auto& b) { return a.first == b.first; }), bones.end());
            return bones;
        }

        uint32_t OneNameHash(const std::string& name)
        {
            uint32_t h = 2166136261u;
            for (char c : name)
                h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
            return h;
        }

        uint32_t NameHash(const std::vector<std::pair<std::string, char*>>& bones)
        {
            uint32_t h = 2166136261u;
            for (const auto& b : bones)
                for (char c : b.first)
                    h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
            return h;
        }

        void ToQuat(const float* m, float* q)
        {
            float trace = m[0] + m[4] + m[8];
            if (trace > 0)
            {
                float s = std::sqrt(trace + 1.0f) * 2;
                q[3] = 0.25f * s;
                q[0] = (m[7] - m[5]) / s;
                q[1] = (m[2] - m[6]) / s;
                q[2] = (m[3] - m[1]) / s;
            }
            else if (m[0] > m[4] && m[0] > m[8])
            {
                float s = std::sqrt(1.0f + m[0] - m[4] - m[8]) * 2;
                q[3] = (m[7] - m[5]) / s;
                q[0] = 0.25f * s;
                q[1] = (m[1] + m[3]) / s;
                q[2] = (m[2] + m[6]) / s;
            }
            else if (m[4] > m[8])
            {
                float s = std::sqrt(1.0f + m[4] - m[0] - m[8]) * 2;
                q[3] = (m[2] - m[6]) / s;
                q[0] = (m[1] + m[3]) / s;
                q[1] = 0.25f * s;
                q[2] = (m[5] + m[7]) / s;
            }
            else
            {
                float s = std::sqrt(1.0f + m[8] - m[0] - m[4]) * 2;
                q[3] = (m[3] - m[1]) / s;
                q[0] = (m[2] + m[6]) / s;
                q[1] = (m[5] + m[7]) / s;
                q[2] = 0.25f * s;
            }
        }

        void ToMatrix(const float* q, float* m)
        {
            float x = q[0], y = q[1], z = q[2], w = q[3];
            float n = std::sqrt(x * x + y * y + z * z + w * w);
            if (n < 1e-6f)
                return;
            x /= n; y /= n; z /= n; w /= n;
            m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * w);     m[2] = 2 * (x * z + y * w);
            m[3] = 2 * (x * y + z * w);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - x * w);
            m[6] = 2 * (x * z - y * w);     m[7] = 2 * (y * z + x * w);     m[8] = 1 - 2 * (x * x + y * y);
        }

        // the ragdoll's physics body on a bone (bone node -> collision object +0x1C -> its world object +0x10), if it is
        // a bhkRigidBody (NiRTTI 0x012681C0; NiObject vtable slot 2 is GetRTTI, an NiRTTI is {name, parent})
        void* BodyOf(char* bone)
        {
            char* collision = *reinterpret_cast<char**>(bone + 0x1C);
            char* body = collision ? *reinterpret_cast<char**>(collision + 0x10) : nullptr;
            if (!body)
                return nullptr;
            void** vtbl = *reinterpret_cast<void***>(body);
            const void* rtti = vtbl ? reinterpret_cast<const void*(__thiscall*)(void*)>(vtbl[2])(body) : nullptr;
            for (int i = 0; rtti && i < 16; ++i, rtti = reinterpret_cast<const void* const*>(rtti)[1])
                if (reinterpret_cast<uintptr_t>(rtti) == 0x012681C0)
                    return body;
            return nullptr;
        }

        void BodyGet(void* body, float* pos, float* quat)
        {
            reinterpret_cast<void*(__thiscall*)(void*, float*)>(0x00560BC0)(body, pos);
            reinterpret_cast<void(__thiscall*)(void*, float*)>(0x00560C20)(body, quat);
        }

        void BodySet(void* body, const float* pos, const float* quat)
        {
            static const float kZero[3] = {};
            reinterpret_cast<void(__thiscall*)(void*, int)>(0x00561580)(body, 1);
            reinterpret_cast<void(__thiscall*)(void*, const float*)>(0x005610F0)(body, pos);
            reinterpret_cast<void(__thiscall*)(void*, const float*)>(0x00561150)(body, quat);
            reinterpret_cast<void(__thiscall*)(void*, const float*)>(0x005615D0)(body, kZero);
            reinterpret_cast<void(__thiscall*)(void*, const float*)>(0x00561630)(body, kZero);
        }

        char* FindNamed(char* object, const char* name, int depth)
        {
            char* node = AsNode(object);
            if (!node || depth > 64)
                return nullptr;
            const char* n = *reinterpret_cast<const char* const*>(node + kName);
            if (n && _stricmp(n, name) == 0)
                return node;
            char* const* children = *reinterpret_cast<char* const* const*>(node + layout::kNiNodeChildren);
            uint16_t slots = *reinterpret_cast<const uint16_t*>(node + layout::kNiNodeChildSlots);
            for (uint16_t i = 0; children && slots <= 512 && i < slots; ++i)
                if (children[i])
                    if (char* found = FindNamed(children[i], name, depth + 1))
                        return found;
            return nullptr;
        }

        void* FindLimbStart(TESObjectREFR* actor, const char* name)
        {
            char* root = actor && name && *name ? reinterpret_cast<char*>(actor->GetNiNode()) : nullptr;
            return root ? FindNamed(root, name, 0) : nullptr;
        }

        bool IsUnder(char* node, char* top)   // node is top or below it (NiAVObject parent at +0x18)
        {
            for (int i = 0; node && i < 64; ++i, node = *reinterpret_cast<char**>(node + 0x18))
                if (node == top)
                    return true;
            return false;
        }

        int16_t Pack(float v) { return static_cast<int16_t>(std::lround((std::clamp)(v, -1.0f, 1.0f) * 32767.0f)); }
        float Unpack(int16_t v) { return static_cast<float>(v) / 32767.0f; }
    }

    const void* ModelOf(TESObjectREFR* ref) { return ref ? ref->GetNiNode() : nullptr; }

    bool ReadRagdollPose(TESObjectREFR* actor, net::NpcPose& out)
    {
        auto bones = Bones(actor);
        if (bones.size() < 4 || bones.size() > net::kMaxPoseBones)
        {
            static int s_logged = 0;
            if (s_logged++ < 3)
            {
                std::string names;
                for (size_t i = 0; i < bones.size() && i < 12; ++i)
                    names += bones[i].first + ", ";
                LOG_DEBUG("Ragdoll: %zu bones (need 4..%zu): %s... (3D %p)", bones.size(), net::kMaxPoseBones,
                    names.c_str(), actor ? actor->GetNiNode() : nullptr);
            }
            return false;
        }
        out.bonesHash = NameHash(bones);
        out.names.resize(bones.size());
        for (size_t i = 0; i < bones.size(); ++i)
            out.names[i] = OneNameHash(bones[i].first);
        out.x = actor->posX;
        out.y = actor->posY;
        out.z = actor->posZ;
        if (char* node = reinterpret_cast<char*>(actor->GetNiNode()))
        {
            const float* t = reinterpret_cast<const float*>(node + layout::kNiLocalTranslate);
            out.nodeX = t[0];
            out.nodeY = t[1];
            out.nodeZ = t[2];
            float q[4];
            ToQuat(reinterpret_cast<const float*>(node + kRotate), q);
            for (int k = 0; k < 4; ++k)
                out.nodeQuat[k] = Pack(q[k]);
        }
        out.quats.resize(bones.size() * 4);
        for (size_t i = 0; i < bones.size(); ++i)
        {
            const float* m = reinterpret_cast<const float*>(bones[i].second + kRotate);
            float q[4];
            ToQuat(m, q);
            for (int k = 0; k < 4; ++k)
                out.quats[i * 4 + k] = Pack(q[k]);
        }
        out.world.resize(bones.size() * net::NpcPose::kWorldPerBone);
        for (size_t i = 0; i < bones.size(); ++i)
        {
            int16_t* w = &out.world[i * net::NpcPose::kWorldPerBone];
            void* body = BodyOf(bones[i].second);
            if (!body)
                continue;
            float t[4] = {}, q[4] = {};
            BodyGet(body, t, q);
            for (int k = 0; k < 4; ++k)
                w[k] = Pack(q[k]);
            const float from[3] = {out.x, out.y, out.z};
            for (int k = 0; k < 3; ++k)
                w[4 + k] = static_cast<int16_t>(std::lround((std::clamp)((t[k] - from[k]) * net::NpcPose::kWorldUnit,
                    -32767.0f, 32767.0f)));
        }
        auto rootIt = std::find_if(bones.begin(), bones.end(), [](const auto& b) { return b.first == "Bip01"; });
        const float* root = reinterpret_cast<const float*>((rootIt != bones.end() ? rootIt : bones.begin())->second +
            layout::kNiLocalTranslate);
        out.rootX = root[0];
        out.rootY = root[1];
        out.rootZ = root[2];
        return true;
    }

    bool ApplyRagdollPose(TESObjectREFR* actor, const net::NpcPose& pose, bool rest)
    {
        for (float v : {pose.x, pose.y, pose.z, pose.nodeX, pose.nodeY, pose.nodeZ, pose.rootX, pose.rootY, pose.rootZ})
            if (!std::isfinite(v))
                return false;
        if (!actor || !actor->GetNiNode())
            return false;
        auto bones = Bones(actor);
        if (bones.empty() || pose.names.empty() || pose.names.size() * 4 != pose.quats.size())
            return false;
        std::vector<int> match(pose.names.size(), -1);
        size_t matched = 0;
        for (size_t i = 0; i < pose.names.size(); ++i)
            for (size_t j = 0; j < bones.size(); ++j)
                if (OneNameHash(bones[j].first) == pose.names[i])
                {
                    match[i] = static_cast<int>(j);
                    ++matched;
                    break;
                }
        if (matched * 2 < pose.names.size())
            return false;
        std::vector<bool> skip(bones.size(), false);
        if (uint16_t gone = GoneLimbsMask(actor))
            for (int limb = 0; limb < 15; ++limb)
                if (gone & (1u << limb))
                    if (char* start = static_cast<char*>(FindLimbStart(actor, LimbNode(actor, limb))))
                        for (size_t i = 0; i < bones.size(); ++i)
                            if (IsUnder(bones[i].second, start))
                                skip[i] = true;
        for (size_t i = 0; i < pose.names.size(); ++i)
        {
            int j = match[i];
            if (j < 0 || skip[j])
                continue;
            float q[4] = {Unpack(pose.quats[i * 4]), Unpack(pose.quats[i * 4 + 1]), Unpack(pose.quats[i * 4 + 2]),
                Unpack(pose.quats[i * 4 + 3])};
            ToMatrix(q, reinterpret_cast<float*>(bones[j].second + kRotate));
        }
        auto rootIt = std::find_if(bones.begin(), bones.end(), [](const auto& b) { return b.first == "Bip01"; });
        if (rootIt != bones.end())
        {
            float* root = reinterpret_cast<float*>(rootIt->second + layout::kNiLocalTranslate);
            root[0] = pose.rootX;
            root[1] = pose.rootY;
            root[2] = pose.rootZ;
        }
        char* node = reinterpret_cast<char*>(actor->GetNiNode());
        actor->posX = pose.x;
        actor->posY = pose.y;
        actor->posZ = pose.z;
        float* at = reinterpret_cast<float*>(node + layout::kNiLocalTranslate);
        at[0] = pose.nodeX;
        at[1] = pose.nodeY;
        at[2] = pose.nodeZ;
        float nq[4] = {Unpack(pose.nodeQuat[0]), Unpack(pose.nodeQuat[1]), Unpack(pose.nodeQuat[2]), Unpack(pose.nodeQuat[3])};
        ToMatrix(nq, reinterpret_cast<float*>(node + kRotate));
        struct { float time = 0; uint8_t flags[12] = {}; } update;
        reinterpret_cast<void(__thiscall*)(void*, void*)>(addr::kNiAVObjectUpdate)(node, &update);
        if (pose.world.size() == pose.names.size() * net::NpcPose::kWorldPerBone)
            for (size_t i = 0; i < pose.names.size(); ++i)
            {
                const int16_t* w = &pose.world[i * net::NpcPose::kWorldPerBone];
                int j = match[i];
                if (j < 0 || skip[j] || (!w[0] && !w[1] && !w[2] && !w[3]))
                    continue;
                void* body = BodyOf(bones[j].second);
                if (!body)
                    continue;
                float q[4] = {Unpack(w[0]), Unpack(w[1]), Unpack(w[2]), Unpack(w[3])};
                float t[4] = {pose.x + w[4] / net::NpcPose::kWorldUnit, pose.y + w[5] / net::NpcPose::kWorldUnit,
                    pose.z + w[6] / net::NpcPose::kWorldUnit, 0};
                BodySet(body, t, q);
            }
        if (rest)
            for (const auto& b : bones)
                if (void* body = BodyOf(b.second))
                    reinterpret_cast<void(__thiscall*)(void*, int)>(0x00561580)(body, 0);
        return true;
    }

    void BlendRagdollPose(const net::NpcPose& a, const net::NpcPose& b, float t, net::NpcPose& out)
    {
        if (t >= 1.0f || a.quats.size() != b.quats.size() || a.bonesHash != b.bonesHash)
        {
            if (&out != &b)
                out = b;
            return;
        }
        t = (std::max)(0.0f, t);
        auto lerp = [t](float x, float y) { return x + (y - x) * t; };
        net::NpcPose r;
        r.ref = b.ref;
        r.bonesHash = b.bonesHash;
        r.names = b.names;
        r.x = lerp(a.x, b.x); r.y = lerp(a.y, b.y); r.z = lerp(a.z, b.z);
        r.nodeX = lerp(a.nodeX, b.nodeX); r.nodeY = lerp(a.nodeY, b.nodeY); r.nodeZ = lerp(a.nodeZ, b.nodeZ);
        std::copy(std::begin(b.nodeQuat), std::end(b.nodeQuat), r.nodeQuat);
        r.rootX = lerp(a.rootX, b.rootX); r.rootY = lerp(a.rootY, b.rootY); r.rootZ = lerp(a.rootZ, b.rootZ);
        r.quats.resize(b.quats.size());
        for (size_t i = 0; i + 3 < b.quats.size(); i += 4)
        {
            float qa[4], qb[4], dot = 0;
            for (int k = 0; k < 4; ++k)
            {
                qa[k] = Unpack(a.quats[i + k]);
                qb[k] = Unpack(b.quats[i + k]);
                dot += qa[k] * qb[k];
            }
            float sign = dot < 0 ? -1.0f : 1.0f;
            float q[4], n = 0;
            for (int k = 0; k < 4; ++k)
            {
                q[k] = lerp(qa[k], qb[k] * sign);
                n += q[k] * q[k];
            }
            n = n > 1e-8f ? 1.0f / std::sqrt(n) : 0.0f;
            for (int k = 0; k < 4; ++k)
                r.quats[i + k] = n ? Pack(q[k] * n) : b.quats[i + k];
        }
        if (a.world.size() == b.world.size() && !b.world.empty())
        {
            constexpr size_t kPer = net::NpcPose::kWorldPerBone;
            r.world.resize(b.world.size());
            for (size_t i = 0; i + kPer <= b.world.size(); i += kPer)
            {
                float dot = 0, q[4], n = 0;
                for (int k = 0; k < 4; ++k)
                    dot += Unpack(a.world[i + k]) * Unpack(b.world[i + k]);
                float sign = dot < 0 ? -1.0f : 1.0f;
                for (int k = 0; k < 4; ++k)
                {
                    q[k] = lerp(Unpack(a.world[i + k]), Unpack(b.world[i + k]) * sign);
                    n += q[k] * q[k];
                }
                n = n > 1e-8f ? 1.0f / std::sqrt(n) : 0.0f;
                for (int k = 0; k < 4; ++k)
                    r.world[i + k] = n ? Pack(q[k] * n) : b.world[i + k];
                const float pa[3] = {a.x, a.y, a.z}, pb[3] = {b.x, b.y, b.z}, pr[3] = {r.x, r.y, r.z};
                for (int k = 0; k < 3; ++k)
                {
                    float wa = pa[k] + a.world[i + 4 + k] / net::NpcPose::kWorldUnit;
                    float wb = pb[k] + b.world[i + 4 + k] / net::NpcPose::kWorldUnit;
                    r.world[i + 4 + k] = static_cast<int16_t>(std::lround((std::clamp)((lerp(wa, wb) - pr[k]) *
                        net::NpcPose::kWorldUnit, -32767.0f, 32767.0f)));
                }
            }
        }
        else
            r.world = b.world;
        out = std::move(r);
    }

    int HideDoubledLimbPieces(TESObjectREFR* actor)
    {
        char* root = actor ? AsNode(reinterpret_cast<char*>(actor->GetNiNode())) : nullptr;
        if (!root)
            return 0;
        std::map<std::string, int> seen;
        int hidden = 0;
        std::vector<std::pair<char*, int>> stack{{root, 0}};
        while (!stack.empty())
        {
            auto [object, depth] = stack.back();
            stack.pop_back();
            char* node = AsNode(object);
            if (!node || depth > 48)
                continue;
            const char* name = *reinterpret_cast<const char* const*>(node + kName);
            if (name && std::strncmp(name, "DismemberedLimb", 15) == 0)
            {
                auto& flags = *reinterpret_cast<uint32_t*>(node + 0x30);
                if (!(flags & 1) && seen[name]++ != 0)
                {
                    reinterpret_cast<bool(__cdecl*)(char*, bool, bool)>(0x00C69EE0)(node, true, true);
                    flags |= 1;
                    ++hidden;
                }
                continue;
            }
            char* const* children = *reinterpret_cast<char* const* const*>(node + layout::kNiNodeChildren);
            uint16_t slots = *reinterpret_cast<const uint16_t*>(node + layout::kNiNodeChildSlots);
            if (!children || slots > 512)
                continue;
            for (int k = static_cast<int>(slots) - 1; k >= 0; --k)
                if (children[k])
                    stack.push_back({children[k], depth + 1});
        }
        return hidden;
    }

    void* FindBone(TESObjectREFR* actor, const char* bone)
    {
        for (const auto& b : Bones(actor))
            if (b.first == bone)
                return b.second;
        return nullptr;
    }

    void RotateLocal(void* node, int axis, float angle)
    {
        if (!node || axis < 0 || axis > 2)
            return;
        float* m = reinterpret_cast<float*>(static_cast<char*>(node) + kRotate);
        float c = std::cos(angle), s = std::sin(angle), r[9];
        float a[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        int i = (axis + 1) % 3, j = (axis + 2) % 3;
        a[i * 3 + i] = c; a[i * 3 + j] = -s; a[j * 3 + i] = s; a[j * 3 + j] = c;
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                r[row * 3 + col] = m[row * 3] * a[col] + m[row * 3 + 1] * a[3 + col] + m[row * 3 + 2] * a[6 + col];
        std::memcpy(m, r, sizeof(r));
    }

    bool BoneWorldPos(TESObjectREFR* actor, const char* bone, float* xyz)
    {
        for (const auto& b : Bones(actor))
            if (b.first == bone)
            {
                const float* t = reinterpret_cast<const float*>(b.second + kWorldTranslate);
                xyz[0] = t[0];
                xyz[1] = t[1];
                xyz[2] = t[2];
                return true;
            }
        return false;
    }

    namespace
    {
        void RestUnder(char* object, int depth)
        {
            char* node = AsNode(object);
            if (!node || depth > 32)
                return;
            if (void* body = BodyOf(node))
            {
                static const float kZero[3] = {};
                reinterpret_cast<void(__thiscall*)(void*, const float*)>(0x005615D0)(body, kZero);
                reinterpret_cast<void(__thiscall*)(void*, const float*)>(0x00561630)(body, kZero);
            }
            char* const* children = *reinterpret_cast<char* const* const*>(node + layout::kNiNodeChildren);
            uint16_t slots = *reinterpret_cast<const uint16_t*>(node + layout::kNiNodeChildSlots);
            for (uint16_t i = 0; children && slots <= 512 && i < slots; ++i)
                if (children[i])
                    RestUnder(children[i], depth + 1);
        }
    }

    void RestBodies(TESObjectREFR* ref)
    {
        if (char* root = ref ? reinterpret_cast<char*>(ref->GetNiNode()) : nullptr)
            RestUnder(root, 0);
    }

    float RagdollPoseChange(const net::NpcPose& a, const net::NpcPose& b)
    {
        if (a.quats.size() != b.quats.size() || a.bonesHash != b.bonesHash)
            return 1e9f;
        float most = 0;
        for (size_t i = 0; i < a.quats.size(); ++i)
            most = (std::max)(most, std::fabs(Unpack(a.quats[i]) - Unpack(b.quats[i])));
        float dx = a.rootX - b.rootX, dy = a.rootY - b.rootY, dz = a.rootZ - b.rootZ;
        float px = a.x - b.x, py = a.y - b.y, pz = a.z - b.z;
        return (std::max)({most * 100.0f, std::sqrt(dx * dx + dy * dy + dz * dz), std::sqrt(px * px + py * py + pz * pz)});
    }
}
