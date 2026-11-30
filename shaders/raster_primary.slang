#pragma once
#include "bsdf.slang"
#include "bindings.slang"
#include "sampling.slang"

// Primary hit read from the raster G-buffer instead of tracing primary rays.
// World position is reconstructed from the camera ray and the stored ray length.
struct RasterPrimaryHit {
    float3 diffuseAlbedo;
    float3 specularAlbedo; 
    bool specularBounce; 

    float3 albedo;
    float3 emission;
    bool emissive;
    float metallic;
    float transmissiveness;
    float ior;
    float3 pos; // calculated using camPos + cameraDir * depth
    float4 normalRoughness; // normalRoughnessImage
    float2 motionVectors; // motionVectorImage
    float depth; // depthImage

    float3 cameraDir;
    float3 normal; // derived from normalRoughnessImage
    float roughness; // derived from normalRoughnessImage
    bool valid; // whether the pixel has a real rasterized surface(aka if that pixel is on a surface)

    // Filled by samplePrimaryBounce. The G-buffer does not store a light sample or a bounce.
    float3 directLight;
    float3 throughput;
    float pdf;
    bool hasBounce;
    float3 bounceOrigin;
    float3 bounceDir;
};

// given pixel on the image, returns 3D world-space direction vector from camera's pinhole through that pixel on the virtual image plane 
float3 pinholeCameraDirection(float2 samplePos, float2 imageSize) {
    float aspect = imageSize.x / imageSize.y;
    float2 ndc = float2((samplePos.x - imageSize.x / 2.f) / (imageSize.x / 2.f), (imageSize.y / 2.f - samplePos.y) / (imageSize.y / 2.f));
    return normalize(pc.cam->camForward + pc.cam->camRight * tan(pc.cam->fov / 2.f) * ndc.x * aspect + pc.cam->camUp * tan(pc.cam->fov / 2.f) * ndc.y);
}

RasterPrimaryHit loadRasterPrimaryHit(uint2 pixel, float2 imageSize) {
    RasterPrimaryHit primary = {};
    primary.cameraDir = pinholeCameraDirection(float2(pixel) + select((pc.flags & EngineStateFlags::RAY_RECONSTRUCTION), .5f - pc.cam->jitter, .5f), imageSize);

    float4 albedoEmission = albedoEmissionImage[pixel];
    float4 metallicTransmissionIor = metallicTransmissionIorImage[pixel];
    // RGB stores albedo, or textured emission when A contains emission strength.
    bool emissive = albedoEmission.w > 0.f;
    primary.emissive = emissive;
    primary.albedo = emissive ? float3(0.f) : albedoEmission.xyz;
    primary.emission = emissive ? albedoEmission.xyz * albedoEmission.w : float3(0.f);
    primary.metallic = metallicTransmissionIor.x;
    primary.transmissiveness = metallicTransmissionIor.y;
    primary.ior = metallicTransmissionIor.z + 1.f;

    primary.normalRoughness = normalRoughnessImage[pixel];
    primary.motionVectors = motionVectorImage[pixel];
    primary.depth = depthImage[pixel];

    primary.normal = primary.normalRoughness.xyz;
    primary.roughness = primary.normalRoughness.w;
    // Uncovered pixels are cleared to zero.
    primary.valid = primary.depth > 0.f && primary.depth < INFINITY; // if pixel is on a surface, the depth is positive and finite distance 
    primary.pos = pc.cam->camPos + primary.cameraDir * primary.depth;

    primary.directLight = float3(0.f);
    primary.throughput = float3(1.f);
    primary.pdf = 0.f;
    primary.hasBounce = false;
    primary.bounceOrigin = primary.pos + primary.normal * EPSILON;
    primary.bounceDir = float3(0.f);

    primary.diffuseAlbedo = float3(0.f); 
    primary.specularAlbedo = float3(0.f); 
    return primary;
}

// The raster pass replaced the camera ray, so the primary surface is shaded here.
// Similar to closestHit: a light sample, then a BSDF sample for the next ray.
void samplePrimaryBounce(inout RasterPrimaryHit primary) {
    if (!primary.valid) {
        float2 uv = float2(atan2(primary.cameraDir.z, primary.cameraDir.x), asin(primary.cameraDir.y));
        uv = uv * float2(1.f / (2.f * PI), -1.f / PI) + float2(.5f);
        primary.directLight = hdrImage.SampleLevel(samplers[0], uv, 0.f).rgb;
        return;
    }
    // Match closestHit: emissive surfaces terminate the path.
    if (primary.emissive) {
        primary.directLight = primary.emission;
        return;
    }

    float3 worldNor = primary.normal;
    float norLen = length(worldNor);
    if (norLen <= EPSILON) return;
    worldNor /= norLen; // normalizes the normal 
    // cameraDir points from the eye toward the hit. A front face points back at the eye.
    if (dot(worldNor, primary.cameraDir) > 0.f) worldNor = -worldNor;
    primary.normal = worldNor;

    PointInfo pointInfo = {};
    pointInfo.nor = worldNor;
    pointInfo.tan = fallbackTangent(worldNor);

    float3 wo = -mulNor(pointInfo, primary.cameraDir);
    if (wo.z < EPSILON) return;

    PBR pbr = {};
    pbr.color = float4(primary.albedo, 1.f);
    pbr.metallicRoughness = float2(clamp(primary.metallic, 0.f, 1.f), max(primary.roughness, EPSILON));
    pbr.transmissiveness = primary.transmissiveness;
    pbr.etaA = 1.f;
    pbr.etaB = primary.ior;
    // sample 1 light from hit position, evaluate BSDF toward it 
    {
        LightSample ls = sampleLight(pc.sceneData, primary.pos);
        if (ls.pr > 0.f) {
            float3 wiLight = normalize(mulNor(pointInfo, ls.dir.xyz));
            if (wiLight.z != 0.f) {
                float3 bsdf;
                float bsdfPdf;
                evalCookTorrance(wo, wiLight, pbr, bsdf, bsdfPdf); // no need for evalCookTorrance2 because diffuseAlbedo and specularAlbedo are evaluated for all regardless

                if (any(bsdf > 0.f) && shadowRayCast(primary.pos + worldNor * sign(wiLight.z) * EPSILON, ls.dir.xyz, ls.dir.w - 2.f * EPSILON))
                    primary.directLight = bsdf * ls.radiance * powerHeuristic(1, ls.pr, 1, bsdfPdf) / ls.pr;
            }
        }
    }

    // always evaluate diffuseAlbedo and specularAlbedo for all, regardless of sampleWi or wiLight conditions
    evalAlbedos(wo, pbr,  primary.diffuseAlbedo, primary.specularAlbedo);  

    // sampleWi picks random outgoing direction, and evaluates that direction's BSDF value and prob 
    float2 xi = float2(rand(), rand());
    float lobe = rand();
    float3 wi;
    bool valid = sampleWi(wo, pbr, lobe, xi, wi);

    // Same diffuse-lobe probability sampleWi uses; anything above it is a specular sample
    float fn = fDielectric(wo, float3(0, 0, 1), pbr.etaA, pbr.etaB).x;
    float pDiffuse = (1.f - pbr.metallicRoughness.x) * (1.f - pbr.transmissiveness) * (1.f - fn);
    primary.specularBounce = valid && lobe >= pDiffuse;
    float3 bsdf = float3(0.f);
    float pdf = 0.f;
    if (valid) evalCookTorrance(wo, wi, pbr, bsdf, pdf);
    if (!valid || pdf <= 0.f) return;

    primary.throughput = bsdf / pdf;
    primary.pdf = pdf;
    primary.hasBounce = true;
    primary.bounceDir = normalize(mulNorTranspose(pointInfo, wi));
    primary.bounceOrigin = primary.pos + worldNor * sign(wi.z) * EPSILON;
}