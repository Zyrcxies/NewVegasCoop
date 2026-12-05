// New Vegas Co-op by Zyrcxies (https://github.com/Zyrcxies/NewVegasCoop). Reusing this code? See LICENSE: credit and the same license are required.

#pragma once

#include "net/protocol.h"

#include <string>

class TESObjectREFR;

namespace game
{
    const void* ModelOf(TESObjectREFR* ref);
    bool ReadRagdollPose(TESObjectREFR* actor, net::NpcPose& out);
    bool ApplyRagdollPose(TESObjectREFR* actor, const net::NpcPose& pose, bool rest = false);
    void BlendRagdollPose(const net::NpcPose& a, const net::NpcPose& b, float t, net::NpcPose& out);
    void* FindBone(TESObjectREFR* actor, const char* bone);
    int HideDoubledLimbPieces(TESObjectREFR* actor);
    void RotateLocal(void* node, int axis, float angle);
    bool BoneWorldPos(TESObjectREFR* actor, const char* bone, float* xyz);
    void RestBodies(TESObjectREFR* ref);
    float RagdollPoseChange(const net::NpcPose& a, const net::NpcPose& b);
}
