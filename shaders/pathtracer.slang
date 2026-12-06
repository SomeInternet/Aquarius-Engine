// SHARC defs
#define SHARC_QUERY 0
#define SHARC_UPDATE 0

//Holy shit, I think I love slang
#include "bsdf.slang"

#include "bindings.slang"
#include "hashmap.slang"
// SHARC

#include "raster_primary.slang"

[shader("raygeneration")]
void rayGeneration() {
    seed = pcg2(DispatchRaysIndex().xy) ^ pcg(pc.totalFrames);

    float2 imageSize = (float2)DispatchRaysDimensions().xy;
    uint2 pixel = DispatchRaysIndex().xy;

    RasterPrimaryHit primary = loadRasterPrimaryHit(pixel, imageSize);
    samplePrimaryBounce(primary);

    // write the albedos to the G-buffer
    // Sky and emitters skip evalAlbedos; RR divides by these guides, so they must not be zero there
    bool noSurfaceAlbedo = !primary.valid || primary.emissive;
    diffuseAlbedoImage[pixel] = float4(noSurfaceAlbedo ? float3(.5f) : saturate(primary.diffuseAlbedo), 1.f);
    specularAlbedoImage[pixel] = float4(noSurfaceAlbedo ? float3(0.f) : saturate(primary.specularAlbedo), 1.f);

    float3 throughput = primary.throughput;
    float3 accumulatedLight = primary.directLight;
    float prevBsdfPdf = primary.pdf;
    float prevRoughness = primary.roughness;
    uint depth = 0; // track bounces (sharc)

    #if SHARC_QUERY
        SharcParameters params = createSharcParams(pc.cam->camPos, sharcConfigBuffer[0], sharcHashEntries, sharcAccumulation, sharcResolved, sharcLockBuffer);
    #endif

    float3 cachedRadiance = float3(0.f);
    bool hashMapQueried = false;
    float3 dir = primary.bounceDir; // incoming direction of the reconstruction ray

    // Ray Reconstruction reads 0 as "no specular ray at this pixel": diffuse lobe, sky, emissive, no bounce
    float specHitDist = primary.valid ? 0.f : float(half.maxValue);

    // The camera ray is gone. This trace is the first indirect hit.
    if (primary.valid && primary.hasBounce) {
        depth = 1;

        RayDesc ray;
        ray.Origin = primary.bounceOrigin;
        ray.Direction = primary.bounceDir;
        ray.TMin = EPSILON;
        ray.TMax = INFINITY;

        HitPayload payload = {};
        payload.gBufferWritten = true; // the raster pass owns the primary G-buffer
        payload.seed = seed;

        HitObject hitObject = HitObject::TraceRay(tlas, 0, 0xFF, 0, 0, 0, ray, payload);
        ReorderThread(hitObject);
        HitObject::Invoke<HitPayload>(tlas, hitObject, payload);
        seed = payload.seed;

        // Distance of the reconstruction ray itself, not the shadow ray
        if (primary.specularBounce) {
            // Alpha-cut pass-through: closestHit sets hitLen but nothing scattered, so there is no real hit
            bool alphaPassThrough = hitObject.IsHit() && payload.pdf <= 0.f && payload.throughput.b >= 0.f;
            if (!hitObject.IsHit())
                specHitDist = float(half.maxValue); // max finite R16_SFLOAT; the miss shader never sets hitLen
            else if (!alphaPassThrough)
                specHitDist = payload.hitLen;
        }

        if (EngineStateFlags::GPU_HASH_MAP_HEATMAP & pc.flags) {
            bool found = false;
            float3 hitPos = ray.Origin + ray.Direction * payload.hitLen;
            if (query(pc.hashMap->checkSumBuffer, pc.hashMap->radianceBuffer, pc.hashMap->countBuffer, NUM_HASH_MAP_ENTRIES, float3(0), primary.pos,
            pc.heatMapLod, 1.f, cachedRadiance, pc.flags & EngineStateFlags::GPU_HASH_MAP_HEATMAP) == HashMapResult::ENTRY_FOUND) {
                found = true;
            }
            if (!found) cachedRadiance = float3(0.f);
        } else if (hitObject.IsHit() && (payload.pdf > 0.f || payload.throughput.b < 0.f)) {
            hashMapQueried = true;
            float3 hitPos = ray.Origin + ray.Direction * payload.hitLen;
            bool found = false;
            bool cacheOff = (pc.flags & EngineStateFlags::DEBUG_NO_CACHE) != 0;
            for(int j = MIN_LOD; j <= MAX_LOD && !cacheOff; ++j) {
                if (query(pc.hashMap->checkSumBuffer, pc.hashMap->radianceBuffer, pc.hashMap->countBuffer, NUM_HASH_MAP_ENTRIES, dir, hitPos,
                j, payload.roughness, cachedRadiance, pc.flags & EngineStateFlags::GPU_HASH_MAP_HEATMAP) == HashMapResult::ENTRY_FOUND) {
                    found = true;
                    break;
                }
            }
            if (!found) cachedRadiance = float3(0.f);

            // The cached tail already includes the bounce BSDF. Scale by the primary throughput.
            cachedRadiance *= throughput;
            cachedRadiance = select(isnan(cachedRadiance), float3(0.f), cachedRadiance);
        }

        // SHARC is sampled only when the ORCA lookup missed. One bounce, so a SHARC hit ends the path.
        bool shadedBySharc = false;
#if SHARC_QUERY
        if ((EngineStateFlags::GPU_HASH_MAP_HEATMAP & pc.flags) == 0 && !hashMapQueried && (pc.flags & EngineStateFlags::SHARC) && hitObject.IsHit() && prevBsdfPdf > 0.f && (payload.throughput.b >= 0.f) && (payload.pdf > 0.f)) {
            float3 hitPos = ray.Origin + ray.Direction * payload.hitLen;
            float voxelSize = HashGridGetVoxelSize(HashGridGetLevel(hitPos, params.hashGridParameters), params.hashGridParameters);
            // cannot be shorter than voxel length
            bool lengthCheck = payload.hitLen > voxelSize * sqrt(3.f);

            // cone spread eq from SHARC guide:
            // 2.0∗ray.length∗sqrt(0.5∗a2/(1−a2)
            float roughness = prevRoughness;
            float alphaSq = roughness * roughness * roughness * roughness; // a is material SQUARED
            bool widthCheck = (2.0f * payload.hitLen * sqrt(0.5f * alphaSq / max(1.0f - alphaSq, 1e-6f))) > voxelSize;

            SharcHitData hitData;
            hitData.positionWorld = (pc.flags & EngineStateFlags::RAY_RECONSTRUCTION) ? jitterLookupPos(hitPos, payload.hitNor, voxelSize) : hitPos;
            hitData.normalWorld = payload.hitNor;

            float3 cacheData;
            bool getSuccess = SharcGetCachedRadiance(params, hitData, cacheData, false);
            if (lengthCheck && widthCheck && getSuccess) {
                accumulatedLight += throughput * cacheData;
                shadedBySharc = true;
            }
        }
#endif

        if ((EngineStateFlags::GPU_HASH_MAP_HEATMAP & pc.flags) == 0 && !shadedBySharc) {
            if (hitObject.IsHit()) accumulatedLight += throughput * select(isnan(payload.directLight), float3(0.f), payload.directLight);

            // A negative blue channel means the path ended, on an emitter or the environment
            if (!hitObject.IsHit() || payload.throughput.b < 0.f) {
                payload.throughput.b *= -1.f;
                // MIS weight of the BSDF sample against the chance of light sampling having picked the same point (payload.pdf)
                float misWeight = prevBsdfPdf > 0.f ? powerHeuristic(1, prevBsdfPdf, 1, payload.pdf) : 1.f;
                accumulatedLight += throughput * payload.throughput.rgb * misWeight;
            }
        }
    }
    specHitDistImage[pixel] = specHitDist;

    if (pc.flags & EngineStateFlags::SHARC_HEATMAP) {
        accumulatedLight = depth == 0   ? float3(0.f, 0.f, 1.f)
                           : depth == 1 ? float3(0.f, 1.f, 0.f)
                                        : float3(1.f, 0.f, 0.f);
    }

    /*
    if (pc.flags & EngineStateFlags::RAY_RECONSTRUCTION) {
        radianceImage[DispatchRaysIndex().xy] = radianceImage[DispatchRaysIndex().xy] * float(pc.frameNum) / float(pc.frameNum + 1) +
            float4(accumulatedLight, 1.f) * 1.f / float(pc.frameNum + 1);
    } else {
        radianceImage[DispatchRaysIndex().xy] = radianceImage[DispatchRaysIndex().xy] * float(pc.frameNum) / float(pc.frameNum + 1) +
            float4(accumulatedLight, 1.f) * 1.f / float(pc.frameNum + 1);
    }
    */

    // Direct + first indirect light, plus the attenuated hashmap radiance for the rest of the path
    float3 finalColor = (EngineStateFlags::GPU_HASH_MAP_HEATMAP & pc.flags) ? cachedRadiance : accumulatedLight + cachedRadiance;
    finalColor = select(isnan(finalColor) || isinf(finalColor) || finalColor < 0.f, float3(0.f), finalColor);
    radianceImage[DispatchRaysIndex().xy] = float4(finalColor, 1.f);
    
    if (pc.flags & EngineStateFlags::SELECTION_DEBUG) {
        FirstBounce fb = pc.firstBounce[pixel.y * uint(imageSize.x) + pixel.x];
        bool picked = (fb.betaB & FIRST_BOUNCE_PICKED) != 0;
        radianceImage[pixel] = float4(picked ? float3(0.f, 1.f, 0.f) : float3(0.f), 1.f);
    }
}

[shader("closesthit")]
void closestHit(inout HitPayload payload, in BuiltInTriangleIntersectionAttributes isect) {
    seed = payload.seed;
    payload.directLight = float3(0.f);

    PointInfo pointInfo;
    bool entering;
    float3 gNor;
    {
        float3 barycentrics = float3(1.f - isect.barycentrics.x - isect.barycentrics.y, isect.barycentrics);
        pointInfo = getPointInfo(InstanceID() + GeometryIndex(), PrimitiveIndex(), barycentrics, pc, gNor);

        entering = dot(ObjectRayDirection(), gNor) < 0.f;
        if (dot(ObjectRayDirection(), gNor) > 0.f) gNor *= -1.f;
        if (dot(gNor, pointInfo.nor) < 0.f) {
            pointInfo.nor *= -1.f;
            pointInfo.tan *= -1.f;
        }
    }

    payload.hitLen = RayTCurrent();
    payload.hitNor = normalize(mul(gNor, WorldToObject3x4()).xyz);

    // TODO: Consider an alternative to my current solution to a material index being 0
    // TODO: Drop the image and sampler indices once I'm done with them?
    PBR pbr;
    {
        Material material = pc.sceneData->materials[max(pc.sceneData->deviceSubMeshes[InstanceID() + GeometryIndex()].materialIdx, 0)];

        // Emissive
        // We terminate early on emissive materials
        if (length(material.emission.rgb) > 0.f) {
            float3 emissionColor = material.emission.rgb * (material.emissionImgIdx != -1 ? 
            sceneImages[NonUniformResourceIndex(material.emissionImgIdx)]
                           .SampleLevel(samplers[NonUniformResourceIndex(material.emissionSamplerIdx + 1)], pointInfo.uv, 0.f) .rgb : 
            float3(1.f));

            payload.throughput = emissionColor * material.emission[3];
            payload.throughput.b = min(-payload.throughput.b, -EPSILON);

            //Chance of light sampling having picked this point, for the MIS weight in raygen
            float3 worldGNor = normalize(mul(gNor, WorldToObject3x4()).xyz);
            payload.pdf = triangleLightPdf(pc.sceneData, material, RayTCurrent() * RayTCurrent(), abs(dot(worldGNor, WorldRayDirection())));
            return;
        }

        // APPLY MATERIAL MAPS
        //  Normal map
        if (material.norImgIdx >= 0) {
            float3 mNor = sceneImages[NonUniformResourceIndex(material.norImgIdx)]
                    .SampleLevel(samplers[NonUniformResourceIndex(material.norSamplerIdx + 1)], pointInfo.uv, 0.f) .rgb;

            applyNormalMap(pointInfo, mNor);
        }

        // Metallic-Roughness
        pbr.metallicRoughness = material.metallicRoughness * (material.metallicRoughnessImgIdx != -1 ? 
        sceneImages[NonUniformResourceIndex(material.metallicRoughnessImgIdx)]
                       .SampleLevel(samplers[NonUniformResourceIndex(material.metallicRoughnessSamplerIdx + 1)], pointInfo.uv, 0.f) .bg : 
        float2(1.f));

        // Using .y instead of .g because the Slang syntax highlighting extension behaves really funky... :(
        pbr.metallicRoughness.y = max(pbr.metallicRoughness.y, EPSILON);

        // Albedo
        pbr.color = material.color * (material.colorImgIdx != -1 ? 
        sceneImages[NonUniformResourceIndex(material.colorImgIdx)]
        .SampleLevel( samplers[NonUniformResourceIndex(material.colorSamplerIdx + 1)], pointInfo.uv, 0.f) : 
        float4(1.f));

        if (pbr.color.a < .2f) {
            payload.throughput = float3(1.f);
            payload.pdf = 0.f; //Tells raygen nothing scattered here
            payload.rayDir = WorldRayDirection();
            payload.rayOrigin = WorldRayOrigin() + (RayTCurrent() + EPSILON) * WorldRayDirection();
            payload.seed = seed;
            return;
        }

        pbr.transmissiveness = material.transmissiveness;
        if (material.transmissiveness == 0.f) entering = true;
        pbr.etaA = entering ? 1.f : material.ior;
        pbr.etaB = entering ? material.ior : 1.f;
    }

    float3 wo = -normalize(mulNor(pointInfo, mul(WorldToObject3x4(), float4(WorldRayDirection(), 0.f)).xyz));
    if (wo.z < EPSILON) {
        pointInfo.nor = gNor;
        pointInfo.tan = normalize(pointInfo.tan - gNor * dot(pointInfo.tan, gNor));
        wo = -normalize(mulNor(pointInfo, mul(WorldToObject3x4(), float4(WorldRayDirection(), 0.f)).xyz));
    }
    float3 hitPos = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    float3 worldNor = normalize(mul(ObjectToWorld3x4(), float4(mulNorTranspose(pointInfo, float3(0.f, 0.f, 1.f)), 0.f)));
    
    // fill query fields for SHARC
    payload.hitLen = RayTCurrent();
    payload.hitNor = normalize(mul(gNor, WorldToObject3x4()).xyz);
    payload.roughness = pbr.metallicRoughness.y;

    // Light sampling, weighted against the chance of the BSDF sampling the same direction
    float3 gAlbedo;
    float3 gSpecular;
    {
        LightSample ls = sampleLight(pc.sceneData, hitPos);
        float3 wiLight = normalize(mulNor(pointInfo, mul(WorldToObject3x4(), float4(ls.dir.xyz, 0.f)).xyz));

        if (ls.pr > 0.f && wiLight.z != 0.f) {
            float3 bsdf;
            float bsdfPdf;
            evalCookTorrance2(wo, wiLight, pbr, bsdf, gAlbedo, gSpecular, bsdfPdf);

            //The bsdf already includes the cosine term
            if (any(bsdf > 0.f) && shadowRayCast(hitPos + worldNor * sign(wiLight.z) * EPSILON, ls.dir.xyz, ls.dir.w - 2.f * EPSILON)) {
                payload.directLight = bsdf * ls.radiance * powerHeuristic(1, ls.pr, 1, bsdfPdf) / ls.pr;
            }
        }
    }

    float3 wi;
    {
        //TODO: Optimize
        float2 xi = float2(rand(), rand());
        float rand = rand();

        bool valid = sampleWi(wo, pbr, rand, xi, wi);
        if (valid) evalCookTorrance(wo, wi, pbr, payload.throughput, payload.pdf);
        if (!valid || payload.pdf <= 0.f) {
            payload.throughput = float3(0, 0, -EPSILON);
            payload.pdf = 0.f;
            return;
        }
    }

    payload.rayDir = normalize(mul(ObjectToWorld3x4(), float4(mulNorTranspose(pointInfo, wi), 0.f)).xyz);
    payload.rayOrigin = hitPos + worldNor * sign(wi.z) * EPSILON;
    payload.seed = seed;
}

[shader("miss")]
void miss(inout HitPayload payload) {
    float2 uv = float2(atan2(WorldRayDirection().z, WorldRayDirection().x), asin(WorldRayDirection().y));
    uv *= float2(1.f / (2.f * PI), -1.f / PI); //v is flipped
    uv += float2(.5f);
    payload.throughput = hdrImage.SampleLevel(samplers[0], uv, 0.f).rgb;
    payload.pdf = envLightPdf(pc.sceneData, uv);
    payload.throughput.b = min(-payload.throughput.b, -EPSILON);
}

[shader("anyhit")]
void anyHit() {

}
