// Picks pixels to perform the sparse pass
// Probably roll in the sparse pass which pixels to use for SHaRC + ORCA and which to only use for ORCA

#include "bsdf.slang"

#define BLOCK_X 8
#define BLOCK_Y 8
#define GROUP_SIZE (BLOCK_X * BLOCK_Y)

// for float atomic additin (fit for 32 bit atm)
#define INTIFIED_SCORE_SCALE 1024.0f

struct SelectionState {
    uint scoreSumIntified;
}

struct PushConstantsSelection {
    CameraData *cam;
    SelectionState *state;
    SparsePixelList *sparsePixelsList;
    FirstBounce *firstBounce;

    uint2 imageSize;
    uint frameNum;

    float budget; // est. like w * h /16
    float thresholdRate; // 1/16
    float mirrorMaxRate;
    float roughnessMax; // treat as diffuse if above this factor
    uint32_t applySpecularHeuristics; // 0 to uniform threshold every pixell
    uint32_t applyBalancing; // 0 to skip bugeting, just for debugging
    uint imageSet;
    uint *fastNoise;
}

[[vk::binding(0, 0)]] RWTexture2D<float4> radianceScoreImage; // .w = score
[[vk::binding(1, 0)]] Texture2D<float4> albedoEmissionImage;
[[vk::binding(2, 0)]] Texture2D<float4> metallicTransmissionIorImage;
[[vk::binding(3, 0)]] Texture2D<float> depthImage;
[[vk::binding(4, 0)]] Texture2D<float4> normalRoughnessImage;

[[vk::push_constant]]
PushConstantsSelection pc;

// HELPER FUNCTIONS =========================

// reconstruct view dir from pc info
inline float3 viewDirFromPixel(uint2 px) {
    float2 size = float2(pc.imageSize);
    float aspectRatio = size.x / size.y;
    // Match the raster sample position used by primary-hit reconstruction.
    // Camera jitter is zero when raster jitter is disabled.
    float2 pixel = float2(px) + 0.5f - pc.cam->jitter;
    float2 ndc = float2((pixel.x - size.x * 0.5f) / (size.x * 0.5f),
                        (size.y * 0.5f - pixel.y) / (size.y * 0.5f));

    float tangent = tan(pc.cam->fov * 0.5f);
    return normalize(pc.cam->camForward + pc.cam->camRight * tangent * ndc.x * aspectRatio + pc.cam->camUp * tangent * ndc.y);
};

inline float3 sampleStartingBeta(uint2 px, float3 albedo, float metallic, float roughness,
                                 float3 normal, float3 viewDir, float transmissiveness, float ior, out bool diffuseOnly, out float3 wiWorld) {
    diffuseOnly = false;
    wiWorld = float3(0.0f);

    if (dot(normal, viewDir) < 0.0f) {
        normal = -normal;
    }

    PointInfo pointInfo = {};
    pointInfo.nor = normal;
    pointInfo.tan = fallbackTangent(normal);

    float3 wo = normalize(mulNor(pointInfo, viewDir));
    if (wo.z < EPSILON) {
        return float3(0.0f);
    };

    PBR pbr = {};
    pbr.color = float4(albedo, 1.0f);
    pbr.metallicRoughness = float2(metallic, max(roughness, EPSILON));
    pbr.transmissiveness = transmissiveness;
    pbr.etaA = 1.0f;
    pbr.etaB = ior;

    // borrowed from path tracer logic
    seed = pcg2(px) ^ pcg(pc.frameNum);
    float randomLobe = rand();
    float2 randomDirection = float2(rand(), rand());

    float fresnel = fDielectric(wo, float3(0, 0, 1), pbr.etaA, pbr.etaB).x;
    float diffuseProb = (1.0f - metallic) * (1.0f - pbr.transmissiveness) * (1.0f - fresnel);
    diffuseOnly = randomLobe < diffuseProb;

    float3 wi;
    if (!sampleWi(wo, pbr, randomLobe, randomDirection, wi)) {
        return float3(0.0f);
    };

    float3 bsdf;
    float pdf;
    evalCookTorrance(wo, wi, pbr, bsdf, pdf);
    if (pdf <= 0.0f) {
        return float3(0.0f);
    };

    float3 beta = bsdf / pdf;
    if (any(isnan(beta))) {
        return float3(0.0f);
    }

    wiWorld = mulNorTranspose(pointInfo, wi);
    return beta;

};

// ref ORCA slides
// compute pixel's score based on material prop (albedo, metallic, roughness), normal
inline float computeScore(uint2 px, float3 albedo, float metallic, float roughness, float3 normal, float3 viewDir, float transmissiveness, float ior, out float3 wiWorld, out float3 startingBeta) {
    bool diffuseOnly;
    startingBeta = sampleStartingBeta(px, albedo, metallic, roughness, normal, viewDir, transmissiveness, ior, diffuseOnly, wiWorld);
    
    if (pc.applySpecularHeuristics == 0) {
        return pc.thresholdRate;
    };

    // heuristic part
    float betaLum = saturate(max(startingBeta.r, max(startingBeta.g, startingBeta.b)));
    float fresnelFactor = pow(1.0f - betaLum, 4.0f);
    float scoreForSparsity = diffuseOnly ? 1.0f : min(roughness, fresnelFactor);
    float roughnessAdjust = saturate((pc.roughnessMax - scoreForSparsity) / pc.roughnessMax);

    return lerp(pc.thresholdRate, max(pc.mirrorMaxRate, pc.thresholdRate), roughnessAdjust);
};

// noise for proability in pickPass
#define NOISE_SIZE 128u
#define NUM_SLICES 32u

inline float pixelNoise(uint2 pixel) {
    uint slice = pc.frameNum % NUM_SLICES;

    uint cycle = pc.frameNum / NUM_SLICES;
    uint2 offset = uint2(pcg(cycle), pcg(cycle ^ 0x9E3779B9u)) & (NOISE_SIZE - 1u);

    uint2 pos = (pixel + offset) & (NOISE_SIZE - 1u);
    uint index = (slice * NOISE_SIZE + pos.y) * NOISE_SIZE + pos.x;
    uint byte = (pc.fastNoise[index >> 2] >> (index & 3u) * 8u) & 0xFFu;

    return (float(byte) + 0.5f) * (1.0f / 256.0f);
}

// SCORE + SUM PASS ============================

groupshared float gsWaveSums[GROUP_SIZE];

[shader("compute")]
[numthreads(BLOCK_X, BLOCK_Y, 1)]
void scorePass(uint2 px: SV_DispatchThreadID, uint groupIndex: SV_GroupIndex) {

    float score = 0.0f;
    if (all(px < pc.imageSize)) {
        FirstBounce fb = packFirstBounce(float3(0.0f), float3(0.0f));

        float depth = depthImage[px];
        float4 albedoEmission = albedoEmissionImage[px];
        if (depth > 0.0f && albedoEmission.w <= 0.0f) {
            float4 metallicTransmissionIOR = metallicTransmissionIorImage[px];
            float4 normalRoughness = normalRoughnessImage[px];

            float3 normal = normalize(normalRoughness.xyz);
            float3 viewDir = -viewDirFromPixel(px);
            float ior = metallicTransmissionIOR.z + 1.0f;

            float3 wiWorld, beta;
            score = computeScore(px, albedoEmission.xyz, metallicTransmissionIOR.x, normalRoughness.w, normal, viewDir, metallicTransmissionIOR.y, ior, wiWorld, beta);
            fb = packFirstBounce(wiWorld, beta);
        }
        float4 radianceScore = radianceScoreImage[px];
        radianceScore.w = score;
        radianceScoreImage[px] = radianceScore;

        pc.firstBounce[px.y * pc.imageSize.x + px.x] = fb;
    }

    uint laneCount = WaveGetLaneCount();
    uint waveIndex = groupIndex / laneCount;
    uint numWaves = (GROUP_SIZE + laneCount - 1) / laneCount;

    float waveSum = WaveActiveSum(score);
    if (WaveIsFirstLane()) {
        gsWaveSums[waveIndex] = waveSum;
    };

    GroupMemoryBarrierWithGroupSync();

    if (groupIndex == 0) {
        float groupSum = 0.0f;
        for (uint i = 0; i < numWaves; i++) {
            groupSum += gsWaveSums[i];
        }

        uint intifiedSum = uint(groupSum * INTIFIED_SCORE_SCALE + 0.5f);
        if (intifiedSum > 0) {
            InterlockedAdd(pc.state->scoreSumIntified, intifiedSum);
        }
    }

};

// PICK PASS ==============================
// to balance, pick, write to spb

[shader("compute")]
[numthreads(BLOCK_X, BLOCK_Y, 1)]
void pickPass(uint2 px: SV_DispatchThreadID) {
    if (any(px >= pc.imageSize)) {
        return;
    }

    float score = radianceScoreImage[px].w;
    if (score <= 0.0f) {
        return;
    }

    // balancing!
    float scale = 1.0f;
    if (pc.applyBalancing != 0) {
        float total = float(pc.state->scoreSumIntified) / INTIFIED_SCORE_SCALE;
        scale = total > 0.0f ? pc.budget / total : 0.0f;
    }

    float probability = saturate(score * scale); // prob that pixel got picked for sparse this grame
    if (pixelNoise(px) >= probability) {
        return;
    }

    uint index;
    InterlockedAdd(pc.sparsePixelsList->count, 1u, index);
    if (index < SPARSE_PIXEL_CAPACITY) {
        SparsePixel sp;
        sp.x = int16_t(px.x);
        sp.y = int16_t(px.y);
        pc.sparsePixelsList->pixels[index] = sp;

        // betaB is the picked flag
        pc.firstBounce[px.y * pc.imageSize.x + px.x].betaB |= FIRST_BOUNCE_PICKED;
    }
};
