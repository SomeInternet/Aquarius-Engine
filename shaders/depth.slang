#include "util.slang"

struct DepthPushConstants {
    CameraData *cam;
    VkInstance *instances;
    float3 *posBuffer;
    int instanceIdx;

    EngineStateFlags flags;
};


[[vk::push_constant]]
DepthPushConstants pc;

//Very very light pass
[shader("vertex")]
float4 vertMain(uint32_t idx : SV_VertexID) : SV_Position {
    float3 worldPos;
    float4 fragPos = instanceToClip(pc.cam->currViewProj, pc.instances[pc.instanceIdx], pc.posBuffer[idx], worldPos);
    if (pc.flags & EngineStateFlags::RAY_RECONSTRUCTION) fragPos.xy += pc.cam->clipJitter * fragPos.w;
    return fragPos;
}