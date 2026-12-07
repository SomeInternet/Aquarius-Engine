#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtx/quaternion.hpp>
#include <glm/gtx/transform.hpp>
#include <glm/gtx/matrix_decompose.hpp>
#include <filesystem>
#include <iterator>

#include <tiny_gltf.h>
#include <unordered_set>
#include <unordered_map>
#include <glm/gtc/type_ptr.hpp>
#include <algorithm>

#include "stb_image.h"

#include "allocator.h"
#include "loader.h"
#include "util.h"
#include "init.h"
#include "aliastable.h"

//Helpers for reading from tinyglTF
static float readComponent(const unsigned char *p, int componentType, bool normalized) {
    switch (componentType) {
    case TINYGLTF_COMPONENT_TYPE_FLOAT:
        {
            float x;
            memcpy(&x, p, 4);
            return x;
        }
    case TINYGLTF_COMPONENT_TYPE_BYTE:
        {
            int8_t x;
            memcpy(&x, p, 1);
            return normalized ? static_cast<float>(x) / 127.f : x;
        }
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:
    {
        uint8_t x;
        memcpy(&x, p, 1);
        return normalized ? static_cast<float>(x) / 255.f : x;
    }
    case TINYGLTF_COMPONENT_TYPE_SHORT:
        {
            int16_t x;
            memcpy(&x, p, 2);
            return normalized ? static_cast<float>(x) / 32767.f : x;
        }
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT:
        {
            uint16_t x;
            memcpy(&x, p, 2);
            return normalized ? static_cast<float>(x) / 65535.f : x;
        }
    }
    throw std::runtime_error("Unsupported component type!");
}

static std::vector<float> readAccessorFloats(const tinygltf::Model &model, int accessorIdx) {
    const auto &accessor = model.accessors[accessorIdx];
    const int nComp = tinygltf::GetNumComponentsInType(accessor.type);
    const int compSize = tinygltf::GetComponentSizeInBytes(accessor.componentType);

    std::vector<float> out(accessor.count * nComp, 0.f);
    if (accessor.sparse.isSparse) std::cout << "Loader warning: sparse accessors not supported" << std::endl;
    if (accessor.bufferView < 0) return out;

    const auto &view = model.bufferViews[accessor.bufferView];
    const auto &buffer = model.buffers[view.buffer];
    const int stride = accessor.ByteStride(view);
    if (stride < 0) throw std::runtime_error("Invalid accessor stride!");

    const unsigned char *base = buffer.data.data() + view.byteOffset + accessor.byteOffset;
    for (size_t i = 0; i < accessor.count; ++i)
        for (int c = 0; c < nComp; ++c)
            out[i * nComp + c] = readComponent(base + i * stride + c * compSize, accessor.componentType, accessor.normalized);

    return out;
}

//Helper for octahedral projection
static glm::uint32 octahedral(glm::vec3 v) {
    if (glm::length(v) == 0.f) return glm::packHalf2x16(glm::vec2(-2));

    v /= (glm::abs(v.x) + glm::abs(v.y) + glm::abs(v.z));
    glm::vec2 sign = glm::sign(glm::vec2(v));
    if (sign.x == 0) sign.x = 1.f;
    if (sign.y == 0) sign.y = 1.f;

    glm::vec2 newV = (v.z >= 0.f) ? glm::vec2(v) : (1.f - glm::abs(glm::vec2(v.y, v.x))) * sign;
    return glm::packHalf2x16(newV);
}

//Helper to create the logical outline of the acceleration structure and the scratch buffer
//Color me surprised at how readable this is
static AccelerationStructure createAccelerationStructure(vkb::DispatchTable &dispatchTable, Allocator &allocator, DeviceProperties &deviceProperties,
    VkAccelerationStructureBuildGeometryInfoKHR &buildInfo, uint32_t *maxPrimitiveCounts, AllocatedBuffer &scratchBuffer) {

    VkAccelerationStructureBuildSizesInfoKHR sizes{ .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    dispatchTable.getAccelerationStructureBuildSizesKHR(VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildInfo, maxPrimitiveCounts, &sizes);

    AccelerationStructure newAS{};
    newAS.buffer = allocator.createBuffer(sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, VMA_MEMORY_USAGE_GPU_ONLY, false);
    
    VkAccelerationStructureCreateInfoKHR createInfo{ .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
    createInfo.buffer = newAS.buffer.buffer;
    createInfo.size = sizes.accelerationStructureSize;
    createInfo.type = buildInfo.type;

    VK_CHECK(dispatchTable.createAccelerationStructureKHR(&createInfo, nullptr, &newAS.as));
    VkAccelerationStructureDeviceAddressInfoKHR addressInfo{ .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
    addressInfo.accelerationStructure = newAS.as;
    newAS.address = dispatchTable.getAccelerationStructureDeviceAddressKHR(&addressInfo);

    scratchBuffer = allocator.createBuffer(sizes.buildScratchSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY, false,
        deviceProperties.asProperties.minAccelerationStructureScratchOffsetAlignment);

    buildInfo.dstAccelerationStructure = newAS.as;
    buildInfo.scratchData.deviceAddress = scratchBuffer.address;

    //Keep copies for rebuilding later
    newAS.buildInfo = buildInfo;
    newAS.buildInfo.pGeometries = nullptr;
    if (buildInfo.pGeometries && buildInfo.geometryCount == 1) {
        newAS.geometry = *buildInfo.pGeometries;
    }

    return newAS;
}

//Helper to parse the local transform matrix of a node in the scene graph
static glm::mat4 parseLocalTransform(const tinygltf::Node &node, glm::vec3 *t = nullptr, glm::quat *r = nullptr, glm::vec3 *s = nullptr) {
    if (node.matrix.size() == 16) {
        glm::vec3 skew;
        glm::vec4 perspective;
        if (t && r && s) glm::decompose(glm::mat4(glm::make_mat4(node.matrix.data())), *s, *r, *t, skew, perspective);
        return glm::mat4(glm::make_mat4(node.matrix.data()));
    } 

    //Transformations specified T-R-S
    glm::mat4 transform(1.f);
    if (node.translation.size() == 3) { //X, Y, Z displacement
        transform = glm::translate(transform, glm::vec3(node.translation[0], node.translation[1], node.translation[2]));
        if (t) *t = glm::vec3(node.translation[0], node.translation[1], node.translation[2]);
    }

    if (node.rotation.size() == 4) { //Axis-angle rotation
        glm::quat rot = glm::quat(node.rotation[3], node.rotation[0], node.rotation[1], node.rotation[2]);
        transform *= glm::toMat4(rot);
        if (r) *r = glm::quat(node.rotation[3], node.rotation[0], node.rotation[1], node.rotation[2]);
    }

    if (node.scale.size() == 3) { //X, Y, Z scale
        transform = glm::scale(transform, glm::vec3(node.scale[0], node.scale[1], node.scale[2]));
        if (s) *s = glm::vec3(node.scale[0], node.scale[1], node.scale[2]);
    }

    return transform;
}

static void traverseSceneGraph(const tinygltf::Model &model, int nodeIdx, int parentIdx, const glm::mat4 &parentMatrix,
    std::vector<Instance> &instances, std::unordered_map<int, LightMesh> &emissiveMeshes, std::vector<Instance> &emissiveInstances, std::vector<Node> &nodes, std::vector<int> &updateOrder) {
    const tinygltf::Node &node = model.nodes[nodeIdx];
    glm::mat4 worldMatrix = parentMatrix * parseLocalTransform(node, &nodes[nodeIdx].trans, &nodes[nodeIdx].rot, &nodes[nodeIdx].scale);
    nodes[nodeIdx].parent = parentIdx;
    updateOrder.push_back(nodeIdx);

    if (node.mesh >= 0) {
        Instance instance{};
        instance.transform = worldMatrix;
        instance.mesh = node.mesh;
        instance.node = nodeIdx;
        instances.push_back(instance);

        if (emissiveMeshes.contains(node.mesh)) {
            emissiveInstances.push_back(instance);
        }
    }

    //Recurse on children
    for (int childIdx : node.children) traverseSceneGraph(model, childIdx, nodeIdx, worldMatrix, instances, emissiveMeshes, emissiveInstances, nodes, updateOrder);
}

// Append the demo car before uploading, so it uses the existing material/mesh
// tables and TLAS. The car is rigid and non-emissive; its animations are ignored.
static int appendDrivingModel(tinygltf::Model &model) {
    const char *path = "./models/car.glb";
    if (!std::filesystem::exists(path)) return -1;
    tinygltf::Model car;
    tinygltf::TinyGLTF reader;
    std::string err, warn;
    if (!reader.LoadBinaryFromFile(&car, &err, &warn, path)) {
        std::cout << "Driving model could not be loaded: " << err << std::endl;
        return -1;
    }

    // Match the loader's mesh-only fallback for assets without a scene graph.
    auto ensureScene = [](tinygltf::Model &asset) {
        if (!asset.scenes.empty()) return;
        asset.scenes.emplace_back();
        asset.defaultScene = 0;
        for (int i = 0; i < static_cast<int>(asset.meshes.size()); ++i) {
            tinygltf::Node node;
            node.mesh = i;
            asset.scenes[0].nodes.push_back(static_cast<int>(asset.nodes.size()));
            asset.nodes.push_back(node);
        }
    };
    ensureScene(model);
    ensureScene(car);

    const int bufferOffset = static_cast<int>(model.buffers.size());
    const int viewOffset = static_cast<int>(model.bufferViews.size());
    const int accessorOffset = static_cast<int>(model.accessors.size());
    const int imageOffset = static_cast<int>(model.images.size());
    const int samplerOffset = static_cast<int>(model.samplers.size());
    const int textureOffset = static_cast<int>(model.textures.size());
    const int materialOffset = static_cast<int>(model.materials.size());
    const int meshOffset = static_cast<int>(model.meshes.size());
    const int nodeOffset = static_cast<int>(model.nodes.size());
    auto offsetIndex = [](int &index, int offset) { if (index >= 0) index += offset; };

    for (auto &view : car.bufferViews) offsetIndex(view.buffer, bufferOffset);
    for (auto &accessor : car.accessors) {
        offsetIndex(accessor.bufferView, viewOffset);
        if (accessor.sparse.isSparse) {
            offsetIndex(accessor.sparse.indices.bufferView, viewOffset);
            offsetIndex(accessor.sparse.values.bufferView, viewOffset);
        }
    }
    for (auto &image : car.images) offsetIndex(image.bufferView, viewOffset);
    for (auto &texture : car.textures) {
        offsetIndex(texture.source, imageOffset);
        offsetIndex(texture.sampler, samplerOffset);
    }
    // The existing shader expects a material index even for an unassigned mesh.
    const int defaultMaterial = static_cast<int>(car.materials.size());
    car.materials.emplace_back();
    for (auto &material : car.materials) {
        offsetIndex(material.pbrMetallicRoughness.baseColorTexture.index, textureOffset);
        offsetIndex(material.pbrMetallicRoughness.metallicRoughnessTexture.index, textureOffset);
        offsetIndex(material.normalTexture.index, textureOffset);
        offsetIndex(material.occlusionTexture.index, textureOffset);
        offsetIndex(material.emissiveTexture.index, textureOffset);
    }
    for (auto &mesh : car.meshes) {
        for (auto &primitive : mesh.primitives) {
            offsetIndex(primitive.indices, accessorOffset);
            if (primitive.material < 0) primitive.material = defaultMaterial;
            offsetIndex(primitive.material, materialOffset);
            for (auto &[name, accessor] : primitive.attributes) offsetIndex(accessor, accessorOffset);
            for (auto &target : primitive.targets)
                for (auto &[name, accessor] : target) offsetIndex(accessor, accessorOffset);
        }
    }
    for (auto &node : car.nodes) {
        offsetIndex(node.mesh, meshOffset);
        for (auto &child : node.children) offsetIndex(child, nodeOffset);
    }
    tinygltf::Node root;
    root.name = "Driving car";
    for (int node : car.scenes[car.defaultScene >= 0 ? car.defaultScene : 0].nodes)
        root.children.push_back(node + nodeOffset);

    auto append = [](auto &dst, auto &src) {
        dst.insert(dst.end(), std::make_move_iterator(src.begin()), std::make_move_iterator(src.end()));
    };
    append(model.buffers, car.buffers);
    append(model.bufferViews, car.bufferViews);
    append(model.accessors, car.accessors);
    append(model.images, car.images);
    append(model.samplers, car.samplers);
    append(model.textures, car.textures);
    append(model.materials, car.materials);
    append(model.meshes, car.meshes);
    append(model.nodes, car.nodes);
    const int rootIndex = static_cast<int>(model.nodes.size());
    model.nodes.push_back(root);
    model.scenes[model.defaultScene >= 0 ? model.defaultScene : 0].nodes.push_back(rootIndex);
    return rootIndex;
}

//Adapted from the Vulkan docs tutorial
Scene loader::loadScene(VkDevice &device, Allocator &allocator, const std::string &file, 
    DeviceProperties &deviceProperties, vkb::DispatchTable &dispatchTable) {
	tinygltf::Model model;
	tinygltf::TinyGLTF loader;

	std::string err;
	std::string warn;

	bool ret = loader.LoadBinaryFromFile(&model, &err, &warn, file);

	if (!warn.empty()) std::cout << "Loader warning: " << warn << std::endl;
	if (!err.empty()) std::cout << "Loader error: " << err << std::endl;
	if (!ret) throw std::runtime_error("Loader failed to load glTF file!");

	Scene newScene{};
	newScene.drivingRoot = appendDrivingModel(model);

    //Load the textures
    std::unordered_map<int, int> texToImg;
    std::unordered_map<int, int> texToSampler;

    //Default entries (See bloopers if I remember to include the blooper where everything becomes Testament
    texToImg[-1] = -1;
    texToSampler[-1] = -1;
    for (int i = 0; i < model.textures.size(); ++i) {
        const auto &texture = model.textures[i];
        texToImg[i] = texture.source;
        texToSampler[i] = texture.sampler;
    }

    std::unordered_set<int> srgbTextures;
    std::unordered_map<int, float> emissiveMaterials;
    //Load materials
    std::vector<Material> materials;
    materials.reserve(model.materials.size());
    for (const auto &material : model.materials) {
        Material newMaterial{};

        auto pbr = material.pbrMetallicRoughness;

        newMaterial.color = glm::vec4(pbr.baseColorFactor[0],
            pbr.baseColorFactor[1],
            pbr.baseColorFactor[2],
            pbr.baseColorFactor[3]);

        newMaterial.metallic = pbr.metallicFactor;
        newMaterial.roughness = pbr.roughnessFactor;

        //Extract emission data
        {
            //Check if it supports emissive strength
            auto ext = material.extensions.find("KHR_materials_emissive_strength");
            bool hasEmissiveStrength = ext != material.extensions.end();

            newMaterial.emission = glm::vec4(material.emissiveFactor[0],
                material.emissiveFactor[1],
                material.emissiveFactor[2],
                hasEmissiveStrength ? ext->second.Get("emissiveStrength").GetNumberAsDouble() : 1.f);

            //TODO: Improve this
            if (glm::length(glm::vec3(newMaterial.emission)) > 0.f) {
                emissiveMaterials[materials.size()] = (newMaterial.emission.r + newMaterial.emission.g + newMaterial.emission.b) * newMaterial.emission.a;
            }
        }

        //Extract transmissiveness data
        {
            auto ext = material.extensions.find("KHR_materials_transmission");
            bool hasTransmission = ext != material.extensions.end();

            newMaterial.transmissiveness = hasTransmission ? ext->second.Get("transmissionFactor").GetNumberAsDouble() : 0.f;
        }

        //Extract IOR data
        {
            auto ext = material.extensions.find("KHR_materials_ior");
            bool hasIor = ext != material.extensions.end();

            newMaterial.ior = hasIor ? ext->second.Get("ior").GetNumberAsDouble() : 1.5f;
        }

        //TODO: Extract subsurface scattering and anisotropy data?

        //Resolve the texture indices to image and sampler indices here and now
        newMaterial.colorImgIdx = texToImg[pbr.baseColorTexture.index];
        newMaterial.colorSamplerIdx = texToSampler[pbr.baseColorTexture.index];

        newMaterial.norImgIdx = texToImg[material.normalTexture.index];
        newMaterial.norSamplerIdx = texToSampler[material.normalTexture.index];

        newMaterial.metallicRoughnessImgIdx = texToImg[pbr.metallicRoughnessTexture.index];
        newMaterial.metallicRoughnessSamplerIdx = texToSampler[pbr.metallicRoughnessTexture.index];

        newMaterial.emissionImgIdx = texToImg[material.emissiveTexture.index];
        newMaterial.emissionSamplerIdx = texToSampler[material.emissiveTexture.index];

        if (pbr.baseColorTexture.index >= 0) srgbTextures.insert(model.textures[pbr.baseColorTexture.index].source);
        if (material.emissiveTexture.index >= 0) srgbTextures.insert(model.textures[material.emissiveTexture.index].source);

        materials.push_back(newMaterial);
    }
    newScene.materialBuffer = allocator.uploadBuffer(materials.data(), materials.size() * sizeof(Material), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        VMA_MEMORY_USAGE_GPU_ONLY);

    //Load geometry
    std::unordered_map<int, LightMesh> emissiveMeshes;
	for (const auto &mesh : model.meshes) {
		Mesh newMesh{};

		for (const auto &subMesh : mesh.primitives) {
            SubMesh newSubMesh{};

            if (subMesh.mode != TINYGLTF_MODE_TRIANGLES) {
                newMesh.subMeshes.push_back(newSubMesh);
                continue;
            }

            std::vector<Vertex> vertices;
            std::vector<glm::vec3> pos;

            const tinygltf::Accessor &posAccessor = model.accessors[subMesh.attributes.at("POSITION")];
            const tinygltf::BufferView &posBufferView = model.bufferViews[posAccessor.bufferView];
            const tinygltf::Buffer &posBuffer = model.buffers[posBufferView.buffer];

            //uv's
            bool hasUvs = subMesh.attributes.find("TEXCOORD_0") != subMesh.attributes.end();
            const tinygltf::Accessor *uvAccessor = nullptr;
            const tinygltf::BufferView *uvBufferView = nullptr;
            const tinygltf::Buffer *uvBuffer = nullptr;

            if (hasUvs) {
                uvAccessor = &model.accessors[subMesh.attributes.at("TEXCOORD_0")];
                uvBufferView = &model.bufferViews[uvAccessor->bufferView];
                uvBuffer = &model.buffers[uvBufferView->buffer];
            }

            //Normals
            bool hasNors = subMesh.attributes.find("NORMAL") != subMesh.attributes.end();
            const tinygltf::Accessor *norAccessor = nullptr;
            const tinygltf::BufferView *norBufferView = nullptr;
            const tinygltf::Buffer *norBuffer = nullptr;

            if (hasNors) {
                norAccessor = &model.accessors[subMesh.attributes.at("NORMAL")];
                norBufferView = &model.bufferViews[norAccessor->bufferView];
                norBuffer = &model.buffers[norBufferView->buffer];
            }

            //Tangents
            bool hasTans = subMesh.attributes.find("TANGENT") != subMesh.attributes.end();
            const tinygltf::Accessor *tanAccessor = nullptr;
            const tinygltf::BufferView *tanBufferView = nullptr;
            const tinygltf::Buffer *tanBuffer = nullptr;

            if (hasTans) {
                tanAccessor = &model.accessors[subMesh.attributes.at("TANGENT")];
                tanBufferView = &model.bufferViews[tanAccessor->bufferView];
                tanBuffer = &model.buffers[tanBufferView->buffer];
            }

            vertices.reserve(posAccessor.count);
            pos.reserve(posAccessor.count);
            newSubMesh.vertexCount = posAccessor.count;
            for (size_t i = 0; i < posAccessor.count; ++i) {
                const float *newPos = reinterpret_cast<const float *>(&posBuffer.data[posBufferView.byteOffset + posAccessor.byteOffset + i * 12]);
                pos.emplace_back(newPos[0], newPos[1], newPos[2]);

                Vertex newVertex{};

                if (hasUvs) {
                    if (uvAccessor->componentType != TINYGLTF_COMPONENT_TYPE_FLOAT) throw std::runtime_error("UV's must be floats!");
                    const float *uv = reinterpret_cast<const float *>(&uvBuffer->data[uvBufferView->byteOffset + uvAccessor->byteOffset + i * uvAccessor->ByteStride(*uvBufferView)]);
                    newVertex.uv = glm::packHalf2x16(glm::vec2(uv[0], uv[1]));
                }

                glm::vec3 newNor(0);
                if (hasNors) {
                    const float *nor = reinterpret_cast<const float *>(&norBuffer->data[norBufferView->byteOffset + norAccessor->byteOffset + i * 12]);
                    newNor = glm::vec3(nor[0], nor[1], nor[2]);

                    //Encode the normal with octahedral projection
                    newVertex.nor = octahedral(newNor);
                }
                else {
                    newVertex.nor = glm::packHalf2x16(glm::vec2(-2)); //Signal to compute the normal on the spot
                }
                
                glm::vec3 newTan;
                if (hasTans) {
                    const float *tan = reinterpret_cast<const float *>(&tanBuffer->data[tanBufferView->byteOffset + tanAccessor->byteOffset + i * 16]);
                    newTan = glm::vec3(tan[0], tan[1], tan[2]);

                    //Encode the normal with octahedral projection
                    newVertex.tan = octahedral(newTan);

                    //Store the handedness
                    newVertex.w = tan[3];
                }
                else {
                    newVertex.tan = glm::packHalf2x16(glm::vec2(-2)); //Compute the tangent on the spot
                    newVertex.w = 1.f; //Default to right-handedness
                }

                vertices.push_back(newVertex);
            }

            std::vector<uint32_t> indices;

            if (subMesh.indices >= 0) { //subMesh has indices
                const tinygltf::Accessor &indexAccessor = model.accessors[subMesh.indices];
                const tinygltf::BufferView &indexBufferView = model.bufferViews[indexAccessor.bufferView];
                const tinygltf::Buffer &indexBuffer = model.buffers[indexBufferView.buffer];

                const unsigned char *indexData = &indexBuffer.data[indexBufferView.byteOffset + indexAccessor.byteOffset];
                size_t indexCount = indexAccessor.count;
                size_t indexStride = 0;

                newSubMesh.indexCount = indexAccessor.count;
                // Determine index stride based on component type
                if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                    indexStride = sizeof(uint16_t);
                }
                else if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
                    indexStride = sizeof(uint32_t);
                }
                else if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                    indexStride = sizeof(uint8_t);
                }
                else {
                    throw std::runtime_error("Unsupported index component type");
                }

                indices.reserve(indexCount);

                for (size_t i = 0; i < indexCount; i++) {
                    uint32_t index = 0;

                    if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT)
                    {
                        index = *reinterpret_cast<const uint16_t *>(indexData + i * indexStride);
                    }
                    else if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT)
                    {
                        index = *reinterpret_cast<const uint32_t *>(indexData + i * indexStride);
                    }
                    else if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE)
                    {
                        index = *reinterpret_cast<const uint8_t *>(indexData + i * indexStride);
                    }

                    indices.push_back(index);
                }
            }
            else { //subMesh doesn't have indices
                indices.reserve(posAccessor.count);
                newSubMesh.indexCount = posAccessor.count;
                for (int i = 0; i < posAccessor.count; ++i) indices.push_back(i);
            }

            newSubMesh.materialIdx = subMesh.material;

            newSubMesh.posBuffer = allocator.uploadBuffer(pos.data(), pos.size() * sizeof(glm::vec3),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, VMA_MEMORY_USAGE_GPU_ONLY);

            newSubMesh.vertexBuffer = allocator.uploadBuffer(vertices.data(), vertices.size() * sizeof(Vertex),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY);

            newSubMesh.indexBuffer = allocator.uploadBuffer(indices.data(), indices.size() * sizeof(uint32_t),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, VMA_MEMORY_USAGE_GPU_ONLY);

            newMesh.subMeshes.push_back(newSubMesh);

            if (emissiveMaterials.contains(newSubMesh.materialIdx)) {
                LightSubMesh lightSubMesh{};
                lightSubMesh.indices = std::move(indices);
                lightSubMesh.pos = std::move(pos);
                lightSubMesh.uvs.reserve(vertices.size());
                for (const auto &v : vertices) lightSubMesh.uvs.push_back(v.uv);
                lightSubMesh.mat = newSubMesh.materialIdx;

                //Push
                if (!emissiveMeshes.contains(newScene.meshes.size())) emissiveMeshes[newScene.meshes.size()] = {};
                emissiveMeshes[newScene.meshes.size()].lightSubMeshes.push_back(lightSubMesh);
            }
		}

        newScene.meshes.push_back(newMesh);
	}

    //Load the samplers
    {
        //TODO: Support more sampler types

        for (int i = 0; i < model.samplers.size(); ++i) {
            const auto &sampler = model.samplers[i];
            VkSamplerCreateInfo samplerInfo{ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
            samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
            samplerInfo.minLod = 0;
            samplerInfo.minFilter = VK_FILTER_LINEAR;
            samplerInfo.magFilter = VK_FILTER_LINEAR;
            newScene.samplerCreateInfos.push_back(samplerInfo);
        }
    }

    //Load the images
    newScene.images.reserve(model.images.size());
    newScene.imageViewCreateInfos.reserve(model.images.size() + ENGINE_IMAGES);
    {
        for (int i = 0; i < model.images.size(); ++i) {
            const auto &image = model.images[i];

            VkFormat format = srgbTextures.contains(i) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
            VkExtent3D extent = VkExtent3D(image.width, image.height, 1);

            //TODO: Allocate image on the GPU
            VkImageViewCreateInfo info;
            if (image.bits == 16) {
                std::vector<uint8_t> convertedImage;

                const uint16_t *originalImage = reinterpret_cast<const uint16_t *>(image.image.data());

                convertedImage.reserve(image.width * image.height * 4);
                for (int j = 0; j < image.width * image.height * 4; ++j) {
                    convertedImage.push_back(static_cast<uint8_t>(glm::floor((originalImage[j] * 255.f / 65535.f) + 0.5f)));
                }
                newScene.images.push_back(allocator.createImage(convertedImage.data(), extent, format, VK_IMAGE_USAGE_SAMPLED_BIT, false, &info));
            }
            else {
                newScene.images.push_back(allocator.createImage(image.image.data(), extent, format, VK_IMAGE_USAGE_SAMPLED_BIT, false, &info));
            }

            newScene.imageViewCreateInfos.push_back(info);
        }
    }

    //Build the acceleration structures
    std::vector<std::vector<VkAccelerationStructureGeometryKHR>> blasGeometries;
    std::vector<std::vector<VkAccelerationStructureBuildRangeInfoKHR>> blasRanges;
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> blasBuildInfos;

    std::vector<AllocatedBuffer> scratchBuffers;
    scratchBuffers.reserve(newScene.meshes.size());

    for (int i = 0; i < newScene.meshes.size(); ++i) {
        Mesh &mesh = newScene.meshes[i];
        if (mesh.subMeshes.empty()) continue; //Skip acceleration structure build for meshes with no triangles

        blasGeometries.push_back({});
        blasRanges.push_back({});

        std::vector<uint32_t> triCounts;
        triCounts.reserve(mesh.subMeshes.size());

        for (const SubMesh &subMesh : mesh.subMeshes) {
            VkAccelerationStructureGeometryKHR geometry{ .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
            geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR; //TODO: Modify for transmissive materials
            geometry.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            geometry.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            geometry.geometry.triangles.vertexData.deviceAddress = subMesh.posBuffer.address;
            geometry.geometry.triangles.vertexStride = sizeof(glm::vec3);
            geometry.geometry.triangles.maxVertex = subMesh.vertexCount - 1;
            geometry.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
            geometry.geometry.triangles.indexData.deviceAddress = subMesh.indexBuffer.address;

            blasGeometries.back().push_back(geometry);
            blasRanges.back().push_back({.primitiveCount = subMesh.indexCount / 3});
            triCounts.push_back(subMesh.indexCount / 3);
        }

        //The submeshes are geometries used to build the blas for the mesh which contains them
        VkAccelerationStructureBuildGeometryInfoKHR buildInfo{ .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
        buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildInfo.geometryCount = static_cast<uint32_t>(blasGeometries.back().size());
        buildInfo.pGeometries = blasGeometries.back().data();

        scratchBuffers.push_back({});

        //Create the logical structure for the acceleration structure
        mesh.blas = createAccelerationStructure(dispatchTable, allocator, deviceProperties, buildInfo, triCounts.data(), scratchBuffers.back());

        blasBuildInfos.push_back(buildInfo);
    }

    std::vector<uint32_t> firstSubMesh(newScene.meshes.size());
    std::vector<DeviceSubMesh> subMeshTable; //Flat array of DeviceSubMeshes
    for (size_t i = 0; i < newScene.meshes.size(); ++i) {
        firstSubMesh[i] = subMeshTable.size(); //Get the next free index

        for (const auto &subMesh : newScene.meshes[i].subMeshes) {
            DeviceSubMesh deviceSubMesh{};
            deviceSubMesh.indexBuffer = subMesh.indexBuffer.address;
            deviceSubMesh.posBuffer = subMesh.posBuffer.address;
            deviceSubMesh.vertexBuffer = subMesh.vertexBuffer.address;
            deviceSubMesh.materialIdx = subMesh.materialIdx;
            
            subMeshTable.push_back(deviceSubMesh);
        }
    }
    newScene.subMeshBuffer = allocator.uploadBuffer(subMeshTable.data(), subMeshTable.size() * sizeof(DeviceSubMesh), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        VMA_MEMORY_USAGE_GPU_ONLY, false);

    newScene.nodes.resize(model.nodes.size());
    newScene.nodeTransforms.resize(model.nodes.size(), glm::mat4(1.f));
    newScene.prevNodeTransforms.resize(model.nodes.size(), glm::mat4(1.f));
    //Traverse the scene graph to load instances
    std::vector<Instance> emissiveInstances;
    std::vector<Instance> instances;
    if (!model.scenes.empty()) {
        const tinygltf::Scene &modelScene = model.scenes[model.defaultScene >= 0 ? model.defaultScene : 0];

        for (int root : modelScene.nodes) {
            if (root == newScene.drivingRoot) newScene.drivingFirstInstance = instances.size();
            traverseSceneGraph(model, root, -1, glm::mat4(1.f), instances, emissiveMeshes, emissiveInstances, newScene.nodes, newScene.updateOrder);
        }
    }
    else {
        //Push the meshes with default transforms
        for (int i = 0; i < newScene.meshes.size(); ++i) {
            Instance instance{};
            instance.mesh = i;
            instance.transform = glm::mat4{ 1.f };

            instances.push_back(instance);
        }
    }

    //Load animations
    newScene.animated = !(model.animations.empty());
    //TODO: This loads all animations at once. Might want to consider a smarter way of going about it...
    for (const auto &animation : model.animations) {
        newScene.animations.emplace_back();
        auto &anim = newScene.animations.back();

        //Load samplers
        for (const auto &sampler : animation.samplers) {
            anim.animSamplers.emplace_back();
            auto &samp = anim.animSamplers.back();

            //Read in the times
            samp.times = readAccessorFloats(model, sampler.input);
            if (!samp.times.empty()) anim.duration = std::max(anim.duration, *std::max_element(samp.times.begin(), samp.times.end()));
            
            //Read in the keyframe values
            const auto &outputAccessor = model.accessors[sampler.output];
            int elts = tinygltf::GetNumComponentsInType(outputAccessor.type);
            std::vector<float> rawData = readAccessorFloats(model, sampler.output);

            samp.values.reserve(outputAccessor.count);
            for (int i = 0; i < outputAccessor.count; ++i) {
                samp.values.emplace_back(rawData[i * elts], rawData[i * elts + 1], rawData[i * elts + 2], (elts == 4) ? rawData[i * elts + 3] : 0.f);
            }
        }

        ///Load channels
        for (const auto &channel : animation.channels) {
            anim.animChannels.emplace_back();
            auto &chan = anim.animChannels.back();

            chan.node = channel.target_node;
            chan.sampler = channel.sampler;

            if (channel.target_path == "translation") chan.type = AnimationType::TRANS;
            else if (channel.target_path == "rotation") chan.type = AnimationType::ROT;
            else if (channel.target_path == "scale") chan.type = AnimationType::SCALE;
            else chan.type = AnimationType::UNSUPPORTED;
        }
    }

    //Assumes static lights
    std::vector<LightTriangle> emissiveTriangles;
    std::vector<double> emissiveWeights;
    //Create a flat vector of emissive triangles
    if (!model.scenes.empty()) {
        for (const auto &emissiveInstance : emissiveInstances) {
            LightMesh &emissiveMesh = emissiveMeshes[emissiveInstance.mesh];

            for (const auto &emissiveSubMesh : emissiveMesh.lightSubMeshes) {
                for (int i = 0; i < emissiveSubMesh.indices.size(); i += 3) {
                    LightTriangle lt{};
                    lt.p0 = glm::vec3(emissiveInstance.transform * glm::vec4(emissiveSubMesh.pos[emissiveSubMesh.indices[i]], 1.f));
                    lt.p1 = glm::vec3(emissiveInstance.transform * glm::vec4(emissiveSubMesh.pos[emissiveSubMesh.indices[i + 1]], 1.f));
                    lt.p2 = glm::vec3(emissiveInstance.transform * glm::vec4(emissiveSubMesh.pos[emissiveSubMesh.indices[i + 2]], 1.f));
                    lt.matIdx = emissiveSubMesh.mat;
                    lt.uv0 = emissiveSubMesh.uvs[emissiveSubMesh.indices[i]];
                    lt.uv1 = emissiveSubMesh.uvs[emissiveSubMesh.indices[i + 1]];
                    lt.uv2 = emissiveSubMesh.uvs[emissiveSubMesh.indices[i + 2]];
                    emissiveTriangles.push_back(lt);
                    emissiveWeights.push_back(glm::length(glm::cross(lt.p1 - lt.p0, lt.p2 - lt.p0)) / 2.f * emissiveMaterials[emissiveSubMesh.mat]);
                }
            }
        }
    }
    else {
        for (const auto &[k, emissiveMesh] : emissiveMeshes) {
            for (const auto &emissiveSubMesh : emissiveMesh.lightSubMeshes) {
                for (int i = 0; i < emissiveSubMesh.indices.size(); i += 3) {
                    LightTriangle lt{};
                    lt.p0 = emissiveSubMesh.pos[emissiveSubMesh.indices[i]];
                    lt.p1 = emissiveSubMesh.pos[emissiveSubMesh.indices[i + 1]];
                    lt.p2 = emissiveSubMesh.pos[emissiveSubMesh.indices[i + 2]];
                    lt.matIdx = emissiveSubMesh.mat;
                    lt.uv0 = emissiveSubMesh.uvs[emissiveSubMesh.indices[i]];
                    lt.uv1 = emissiveSubMesh.uvs[emissiveSubMesh.indices[i + 1]];
                    lt.uv2 = emissiveSubMesh.uvs[emissiveSubMesh.indices[i + 2]];
                    emissiveTriangles.push_back(lt);
                    emissiveWeights.push_back(glm::length(glm::cross(lt.p1 - lt.p0, lt.p2 - lt.p0)) / 2.f * emissiveMaterials[emissiveSubMesh.mat]);
                }
            }
        }
    }

    newScene.nLights = emissiveWeights.size();
    //Build the alias table for the emissive meshes
    std::vector<float> pdf;
    std::vector<AliasTableEntry> lightAliasTable = buildAliasTable(emissiveWeights, pdf, &newScene.totalLightWeight);

    //Upload to the GPU
    newScene.lightTriangles = allocator.uploadBuffer(emissiveTriangles.data(), emissiveTriangles.size() * sizeof(LightTriangle),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY);
    newScene.lightStrengthAliasTable = allocator.uploadBuffer(lightAliasTable.data(), lightAliasTable.size() * sizeof(AliasTableEntry),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY);

    std::vector<VkAccelerationStructureInstanceKHR> vkInstances;
    vkInstances.reserve(instances.size());
    newScene.instanceNodes.reserve(instances.size());

    //Convert our instances into instances for Vulkan to use
    const size_t drivingFirstInstance = newScene.drivingFirstInstance;
    newScene.drivingFirstInstance = 0;
    for (size_t i = 0; i < instances.size(); ++i) {
        auto &instance = instances[i];
        if (newScene.meshes[instance.mesh].subMeshes.empty()) continue; //Don't create an instance of a mesh that doesn't have triangles

        if (i < drivingFirstInstance) ++newScene.drivingFirstInstance;

        newScene.instances.push_back(instance);

        VkAccelerationStructureInstanceKHR vkInstance{};
        newScene.instanceNodes.push_back(instance.node);

        //Vulkan instances have a row-major transform matrix that is 3 by 4
        glm::mat4 transformRowMajor = glm::transpose(instance.transform);
        memcpy(&vkInstance.transform, glm::value_ptr(transformRowMajor), sizeof(VkTransformMatrixKHR));
        vkInstance.instanceCustomIndex = firstSubMesh[instance.mesh]; //Sets the builtin index of our instance to our custom value

        vkInstance.mask = 0xFF; //TODO: Look more into this. Apparently this combined with a ray's cull mask allows you to have certain rays interact only with certain instances
        if (newScene.drivingRoot >= 0 && i >= drivingFirstInstance) vkInstance.mask = 0;
        vkInstance.instanceShaderBindingTableRecordOffset = 0;
        vkInstance.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        vkInstance.accelerationStructureReference = newScene.meshes[instance.mesh].blas.address;

        vkInstances.push_back(vkInstance);
    }

    newScene.instanceBuffers.clear();
    for (int i = 0; i < FRAMES_IN_FLIGHT + 1; ++i) {
        newScene.instanceBuffers.push_back(allocator.uploadBuffer(vkInstances.data(), vkInstances.size() * sizeof(VkAccelerationStructureInstanceKHR),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, VMA_MEMORY_USAGE_CPU_TO_GPU, true));
    }

    //TODO: Build the tlas for the scene
    VkAccelerationStructureGeometryKHR tlasGeometry{};
    tlasGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    tlasGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlasGeometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    tlasGeometry.geometry.instances.arrayOfPointers = VK_FALSE;
    tlasGeometry.geometry.instances.data.deviceAddress = newScene.instanceBuffers[0].address;

    VkAccelerationStructureBuildGeometryInfoKHR tlasBuildInfo{};
    tlasBuildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    tlasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlasBuildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tlasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlasBuildInfo.geometryCount = 1;
    tlasBuildInfo.pGeometries = &tlasGeometry;

    uint32_t instanceCount = vkInstances.size();
    newScene.tlas = createAccelerationStructure(dispatchTable, allocator, deviceProperties, tlasBuildInfo, &instanceCount, newScene.tlasScratchBuffer);
    
    VkAccelerationStructureBuildRangeInfoKHR tlasRange{};
    tlasRange.primitiveCount = instanceCount;

    //Build the blases
    allocator.immediateSubmit([&](VkCommandBuffer commandBuffer) {
        std::vector<const VkAccelerationStructureBuildRangeInfoKHR *> pRanges;

        pRanges.reserve(blasRanges.size());
        for (auto &ranges : blasRanges) pRanges.push_back(ranges.data());

        //Batch build the blases
        dispatchTable.cmdBuildAccelerationStructuresKHR(commandBuffer, blasBuildInfos.size(), 
            blasBuildInfos.data(), pRanges.data());

        //Force the tlas build reads to wait for the blas build writes
        //Side note, I think I finally (kind of) understand what this pipeline business is all about.
        //Each command goes through a hardware pipeline. The barrier enforces synchronization between command A's src stage mask and src access mask
        //and command B's dst stage mask and dst access mask, where A and B are determined by their positioning in the command buffer's recording
        VkMemoryBarrier2 barrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        barrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        VkDependencyInfo dependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &barrier;

        vkCmdPipelineBarrier2(commandBuffer, &dependency);

        //Build the tlas
        const VkAccelerationStructureBuildRangeInfoKHR *pTlasRange = &tlasRange;
        dispatchTable.cmdBuildAccelerationStructuresKHR(commandBuffer, 1, &tlasBuildInfo, &pTlasRange);
        });

    //Destroy the scratch buffers
    for (auto &scratchBuffer : scratchBuffers) allocator.destroyBuffer(scratchBuffer);

    newScene.loaded = true;
    return newScene;
}

static void getInterpFacs(std::vector<float> &times, float time, int &i, int &j, float &x) {
    if (time <= times.front()) {
        i = 0;
        j = 0;
        x = 0.f;
        return;
    }
    if (time >= times.back()) {
        i = times.size() - 1;
        j = times.size() - 1;
        x = 0.f;
        return;
    }

    //This is O(log(n)) lookup, it could be nice to make it faster in the future...
    j = std::distance(times.begin(), std::upper_bound(times.begin(), times.end(), time)); //Just learned about lower_bound/upper_bound...yesterday? via a LeetCode.
    i = j - 1;

    x = (time - times[i]) / (times[j] - times[i]);
}

void loader::updateScene(VkDevice &device, Allocator &allocator, Scene &scene, vkb::DispatchTable &dispatchTable, float time, int frameNum) {
    //Interpolate animation values and send them to the nodes
    for (auto &anim : scene.animations) {
        //Wrap time
        float t = anim.duration > 0.f ? std::fmod(time, anim.duration) : 0.f;

        for (auto &chan : anim.animChannels) {
            if (chan.type == AnimationType::UNSUPPORTED) continue;
            if (chan.node < 0 || chan.node >= static_cast<int>(scene.nodes.size())) continue;
            if (chan.sampler < 0 || chan.sampler >= static_cast<int>(anim.animSamplers.size())) continue;

            AnimSampler &samp = anim.animSamplers[chan.sampler];
            if (samp.times.empty() || samp.values.size() < samp.times.size()) continue;

            int i, j;
            float x;
            getInterpFacs(samp.times, t, i, j, x);
            const glm::vec4 &a = samp.values[i], &b = samp.values[j];
            Node &node = scene.nodes[chan.node];

            switch (chan.type) {
            case AnimationType::TRANS: node.trans = glm::mix(glm::vec3(a), glm::vec3(b), x); break;
            case AnimationType::SCALE: node.scale = glm::mix(glm::vec3(a), glm::vec3(b), x); break;
            case AnimationType::ROT:
                node.rot = glm::normalize(glm::slerp(glm::quat(a.w, a.x, a.y, a.z), glm::quat(b.w, b.x, b.y, b.z), x));
                break;
            default: break;
            }
        }
    }

    //Update node transformations
    scene.prevNodeTransforms = scene.nodeTransforms;
    scene.nodeTransforms.resize(scene.nodes.size(), glm::mat4(1.f));
    for (int nodeIdx : scene.updateOrder) {
        const Node &node = scene.nodes[nodeIdx];
        glm::mat4 local = glm::translate(node.trans) * glm::toMat4(node.rot) * glm::scale(node.scale);

        scene.nodeTransforms[nodeIdx] = (node.parent == -1) ? local : scene.nodeTransforms[node.parent] * local;
    }

    //Propagate changes to the instance buffer
    AllocatedBuffer &currInstanceBuffer = scene.instanceBuffers[frameNum % (FRAMES_IN_FLIGHT + 1)];
    auto *instanceBuffer = static_cast<VkAccelerationStructureInstanceKHR *>(currInstanceBuffer.info.pMappedData);
    for (int i = 0; i < scene.instanceNodes.size(); ++i) {
        if (scene.instanceNodes[i] < 0) continue;

        //Vulkan instances have a row-major transform matrix that is 3 by 4
        glm::mat4 transformRowMajor = glm::transpose(scene.nodeTransforms[scene.instanceNodes[i]]);
        memcpy(&instanceBuffer[i].transform, glm::value_ptr(transformRowMajor), sizeof(VkTransformMatrixKHR));
        if (scene.drivingRoot >= 0 && static_cast<size_t>(i) >= scene.drivingFirstInstance)
            instanceBuffer[i].mask = scene.drivingVisible ? 0xFF : 0;
    }
    allocator.flush(currInstanceBuffer);
}

void loader::destroyScene(VkDevice &device, Allocator &allocator, Scene &scene, vkb::DispatchTable &dispatchTable) {
    for (auto &mesh : scene.meshes) {
        for (auto &subMesh : mesh.subMeshes) {
            allocator.destroyBuffer(subMesh.indexBuffer);
            allocator.destroyBuffer(subMesh.posBuffer);
            allocator.destroyBuffer(subMesh.vertexBuffer);
        }

        //TODO: Destroy blas for mesh
        if (mesh.blas.as != VK_NULL_HANDLE) {
            dispatchTable.destroyAccelerationStructureKHR(mesh.blas.as, nullptr);
            allocator.destroyBuffer(mesh.blas.buffer);
        }

        mesh.subMeshes.clear();
    }

    for (auto &instanceBuffer : scene.instanceBuffers) allocator.destroyBuffer(instanceBuffer);
    allocator.destroyBuffer(scene.tlasScratchBuffer);

    scene.meshes.clear();

    allocator.destroyBuffer(scene.materialBuffer);

    //Destroy images
    for (auto &image : scene.images) allocator.destroyImage(image);
    scene.images.clear();

    //allocator.destroyBuffer(scene.instanceBuffer);
    allocator.destroyBuffer(scene.subMeshBuffer);

    allocator.destroyBuffer(scene.lightStrengthAliasTable);
    allocator.destroyBuffer(scene.lightTriangles);

    dispatchTable.destroyAccelerationStructureKHR(scene.tlas.as, nullptr);
    allocator.destroyBuffer(scene.tlas.buffer);
    scene.loaded = false;

}
