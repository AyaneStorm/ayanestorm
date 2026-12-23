/**
 * @file asrtestscene.h
 * asrtestscene.h
 * Made-up geometry and a made-up city for asrenderer_test. The city has the shape of a
 * busy region: many small prims with flat faces, some round objects, and detailed
 * meshes used many times. Some objects move, and some geometry is replaced, on the
 * main thread while the render thread draws.
 * @author chanayane@ayanestorm
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * AyaneStorm Viewer Source Code
 * Copyright (C) 2026, Ayane Lyla
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * $/LicenseInfo$
 */
#pragma once

#include "asrscene.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace asrtest
{

struct Mesh
{
    std::vector<asr::SceneVertex> vertices;
    std::vector<uint16_t> indices;
};

constexpr float TWO_PI = 6.2831853f;

inline asr::SceneVertex vertexAt(float x, float y, float z, float nx, float ny, float nz, float u, float v)
{
    asr::SceneVertex vertex{};
    vertex.position[0] = x;
    vertex.position[1] = y;
    vertex.position[2] = z;
    vertex.normal[0] = nx;
    vertex.normal[1] = ny;
    vertex.normal[2] = nz;
    // Across the normal, for normal maps: x, or y on faces turned along x.
    vertex.tangent[std::fabs(nx) > 0.9f ? 1 : 0] = 1.f;
    vertex.tangent[3] = 1.f;
    vertex.uv[0] = u;
    vertex.uv[1] = v;
    return vertex;
}

// Quads between rows of a grid of (columns + 1) by (rows + 1) vertices.
inline void addGrid(Mesh& mesh, uint32_t rows, uint32_t columns, uint16_t base)
{
    for (uint32_t row = 0; row < rows; ++row)
    {
        for (uint32_t column = 0; column < columns; ++column)
        {
            const uint16_t a = uint16_t(base + row * (columns + 1) + column);
            const uint16_t b = uint16_t(a + 1);
            const uint16_t c = uint16_t(a + columns + 1);
            const uint16_t d = uint16_t(c + 1);
            mesh.indices.insert(mesh.indices.end(), { a, c, b, b, c, d });
        }
    }
}

// Unit radius, outward facing, seen counter-clockwise from outside.
inline Mesh makeSphere(uint32_t rows, uint32_t columns)
{
    Mesh mesh;
    for (uint32_t row = 0; row <= rows; ++row)
    {
        const float theta = float(row) / rows * 3.1415927f;
        for (uint32_t column = 0; column <= columns; ++column)
        {
            const float phi = float(column) / columns * TWO_PI;
            const float x = std::sin(theta) * std::cos(phi);
            const float y = std::sin(theta) * std::sin(phi);
            const float z = std::cos(theta);
            mesh.vertices.push_back(vertexAt(x, y, z, x, y, z, float(column) / columns * 4.f, float(row) / rows * 2.f));
        }
    }
    addGrid(mesh, rows, columns, 0);
    return mesh;
}

// A ring wound around a torus: dense, and folded over itself, like detailed meshes.
inline Mesh makeKnot(uint32_t rows, uint32_t columns)
{
    Mesh mesh;
    const auto centre = [](float t, float out[3])
    {
        const float r = 0.62f + 0.24f * std::cos(3.f * t);
        out[0] = r * std::cos(2.f * t);
        out[1] = r * std::sin(2.f * t);
        out[2] = 0.24f * std::sin(3.f * t);
    };
    for (uint32_t row = 0; row <= rows; ++row)
    {
        const float t = float(row) / rows * TWO_PI;
        float p[3], q[3];
        centre(t, p);
        centre(t + 0.01f, q);
        float along[3] = { q[0] - p[0], q[1] - p[1], q[2] - p[2] };
        const float size = std::sqrt(along[0] * along[0] + along[1] * along[1] + along[2] * along[2]);
        for (float& value : along)
        {
            value /= size;
        }
        // Two axes around the tube.
        float side[3] = { -along[1], along[0], 0.f };
        const float sideSize = std::sqrt(side[0] * side[0] + side[1] * side[1]) + 1e-6f;
        side[0] /= sideSize;
        side[1] /= sideSize;
        const float up[3] = { along[1] * side[2] - along[2] * side[1], along[2] * side[0] - along[0] * side[2],
                              along[0] * side[1] - along[1] * side[0] };
        for (uint32_t column = 0; column <= columns; ++column)
        {
            const float angle = float(column) / columns * TWO_PI;
            const float c = std::cos(angle);
            const float s = std::sin(angle);
            const float n[3] = { side[0] * c + up[0] * s, side[1] * c + up[1] * s, side[2] * c + up[2] * s };
            constexpr float TUBE = 0.11f;
            mesh.vertices.push_back(vertexAt(p[0] + n[0] * TUBE, p[1] + n[1] * TUBE, p[2] + n[2] * TUBE, n[0], n[1], n[2],
                                             float(row) / rows * 12.f, float(column) / columns));
        }
    }
    addGrid(mesh, rows, columns, 0);
    return mesh;
}

// One flat face of a unit box, as a volume face arrives: six of these make a cube.
inline Mesh makeBoxFace(int axis, float sign)
{
    Mesh mesh;
    const int u = (axis + 1) % 3;
    const int v = (axis + 2) % 3;
    for (int corner = 0; corner < 4; ++corner)
    {
        float position[3];
        float normal[3] = { 0.f, 0.f, 0.f };
        position[axis] = 0.5f * sign;
        position[u] = (corner & 1 ? 0.5f : -0.5f);
        position[v] = (corner & 2 ? 0.5f : -0.5f) * sign;
        normal[axis] = sign;
        mesh.vertices.push_back(vertexAt(position[0], position[1], position[2], normal[0], normal[1], normal[2], float(corner & 1), float(corner >> 1)));
    }
    mesh.indices = { 0, 1, 2, 2, 1, 3 };
    return mesh;
}

inline asr::GeometryData build(const Mesh& mesh, const asr::GeometryBox* box = nullptr, const asr::SkinWeights* weights = nullptr)
{
    return asr::buildGeometry(mesh.vertices.data(), uint32_t(mesh.vertices.size()), mesh.indices.data(), uint32_t(mesh.indices.size()), box, weights);
}

// A human body for --closeup: an OBJ, Y up, facing +Z, `scale` metres per unit. A MakeHuman base
// mesh (CC0; shipped with the Anny model, src/anny/data/mpfb2/3dobjs/base.obj, decimetres) is
// read from its 'body' group alone, leaving out its helper shapes; any other file whole (a
// scanned figure, millimetres). Read into metres, Z up, turned to face `front` (x, y), feet at
// 0, quads split, smooth normals. `bald` is set for a 'body' group (no hair of its own).
// False when the file cannot be read or holds no faces.
inline bool loadBody(const std::string& path, const float front[2], float scale, Mesh& mesh, bool& bald, std::vector<Mesh>* full = nullptr)
{
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file)
    {
        return false;
    }
    std::vector<float> positions; // x, y, z: metres, Z up, facing +X before the turn
    std::vector<float> uvs;
    std::vector<std::array<uint32_t, 2>> corners; // position and uv index per triangle corner
    std::vector<std::array<uint32_t, 2>> bodyCorners; // the same, of the 'body' group alone
    bool body = false;
    char line[512];
    while (std::fgets(line, sizeof(line), file))
    {
        if (line[0] == 'v' && line[1] == ' ')
        {
            float x, y, z;
            if (std::sscanf(line + 2, "%f %f %f", &x, &y, &z) == 3)
            {
                positions.insert(positions.end(), { z * scale, x * scale, y * scale }); // a cyclic swap keeps the handedness
            }
        }
        else if (line[0] == 'v' && line[1] == 't')
        {
            float u, v;
            if (std::sscanf(line + 3, "%f %f", &u, &v) == 2)
            {
                uvs.insert(uvs.end(), { u, 1.f - v });
            }
        }
        else if (line[0] == 'g' && line[1] == ' ')
        {
            body = std::strncmp(line + 2, "body", 4) == 0 && (line[6] == '\n' || line[6] == '\r' || line[6] == '\0');
        }
        else if (line[0] == 'f' && line[1] == ' ')
        {
            std::array<uint32_t, 2> face[4];
            uint32_t count = 0;
            for (char* token = std::strtok(line + 2, " \r\n"); token && count < 4; token = std::strtok(nullptr, " \r\n"))
            {
                uint32_t p = 0, t = 0;
                const int read = std::sscanf(token, "%u/%u", &p, &t);
                face[count++] = { p - 1u, read == 2 ? t - 1u : 0u };
            }
            std::vector<std::array<uint32_t, 2>>& into = body ? bodyCorners : corners;
            for (uint32_t k = 1; k + 1 < count; ++k)
            {
                into.push_back(face[0]);
                into.push_back(face[k]);
                into.push_back(face[k + 1]);
            }
        }
    }
    std::fclose(file);
    bald = !bodyCorners.empty();
    if (bald)
    {
        corners.swap(bodyCorners);
    }
    if (corners.empty())
    {
        return false;
    }

    // Turned so its +X faces `front`, standing on z 0.
    const float length = std::max(std::sqrt(front[0] * front[0] + front[1] * front[1]), 1e-6f);
    const float c = front[0] / length, s = front[1] / length;
    float lowest = 1e30f;
    for (size_t i = 0; i < positions.size(); i += 3)
    {
        const float x = positions[i], y = positions[i + 1];
        positions[i] = c * x - s * y;
        positions[i + 1] = s * x + c * y;
        lowest = std::min(lowest, positions[i + 2]);
    }
    for (size_t i = 2; i < positions.size(); i += 3)
    {
        positions[i] -= lowest;
    }

    // Smooth normals per position, so uv seams do not crease the shading.
    std::vector<float> normals(positions.size(), 0.f);
    for (size_t i = 0; i < corners.size(); i += 3)
    {
        const float* a = &positions[corners[i][0] * 3];
        const float* b = &positions[corners[i + 1][0] * 3];
        const float* d = &positions[corners[i + 2][0] * 3];
        const float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
        const float e2[3] = { d[0] - a[0], d[1] - a[1], d[2] - a[2] };
        const float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
        for (uint32_t k = 0; k < 3; ++k)
        {
            for (uint32_t j = 0; j < 3; ++j)
            {
                normals[corners[i + k][0] * 3 + j] += n[j]; // area weighted
            }
        }
    }

    // One vertex per position and uv pair. With `full` given, a mesh that fills its 16-bit
    // indices goes there whole and the next triangle starts another (a hair mesh's 274,000
    // vertices); `mesh` is then the last.
    std::map<std::pair<uint32_t, uint32_t>, uint16_t> unique;
    mesh = Mesh();
    for (size_t i = 0; i < corners.size(); ++i)
    {
        const std::array<uint32_t, 2>& corner = corners[i];
        if (full && i % 3 == 0 && mesh.vertices.size() + 3 > 0xFFFFu)
        {
            full->push_back(std::move(mesh));
            mesh = Mesh();
            unique.clear();
        }
        const auto key = std::make_pair(corner[0], corner[1]);
        auto found = unique.find(key);
        if (found == unique.end())
        {
            if (mesh.vertices.size() >= 0xFFFFu)
            {
                return false; // 16-bit indices
            }
            const float* p = &positions[corner[0] * 3];
            const float* n = &normals[corner[0] * 3];
            const float nl = std::max(std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]), 1e-12f);
            const float u = corner[1] * 2 + 1 < uvs.size() ? uvs[corner[1] * 2] : 0.f;
            const float v = corner[1] * 2 + 1 < uvs.size() ? uvs[corner[1] * 2 + 1] : 0.f;
            found = unique.emplace(key, uint16_t(mesh.vertices.size())).first;
            mesh.vertices.push_back(vertexAt(p[0], p[1], p[2], n[0] / nl, n[1] / nl, n[2] / nl, u, v));
        }
        mesh.indices.push_back(found->second);
    }
    return true;
}

// A creature: a tapering tube standing on a chain of joints one metre apart, each vertex
// weighted between the two joints nearest its height, as a rigged mesh arrives.
constexpr uint32_t CREATURE_JOINTS = 4;
constexpr float CREATURE_HEIGHT = 4.f;
const asr::GeometryBox CREATURE_BOX{ { 0.f, 0.f, CREATURE_HEIGHT * 0.5f }, CREATURE_HEIGHT * 0.5f };

inline Mesh makeTube(uint32_t rows, uint32_t columns, std::vector<asr::SkinWeights>& weights)
{
    Mesh mesh;
    weights.clear();
    for (uint32_t row = 0; row <= rows; ++row)
    {
        const float z = CREATURE_HEIGHT * (1.f - float(row) / rows); // top first, as the sphere, so it faces out
        const float radius = 0.35f * (1.f - 0.5f * z / CREATURE_HEIGHT);
        const float along = std::min(std::max(z - 0.5f, 0.f), float(CREATURE_JOINTS - 1));
        const uint32_t lower = std::min(uint32_t(along), CREATURE_JOINTS - 2);
        const float upper = along - float(lower);
        for (uint32_t column = 0; column <= columns; ++column)
        {
            const float phi = float(column) / columns * TWO_PI;
            mesh.vertices.push_back(vertexAt(radius * std::cos(phi), radius * std::sin(phi), z, std::cos(phi), std::sin(phi), 0.f,
                                             float(column) / columns * 2.f, float(row) / rows * 4.f));
            asr::SkinWeights skin{};
            skin.joints[0] = uint8_t(lower);
            skin.joints[1] = uint8_t(lower + 1);
            skin.weights[1] = uint16_t(std::lround(upper * 65535.f));
            skin.weights[0] = uint16_t(65535 - skin.weights[1]);
            weights.push_back(skin);
        }
    }
    addGrid(mesh, rows, columns, 0);
    return mesh;
}

// The same tube cut in patches of 3 by 3 quads, each with its own vertices, as UV seams and hard
// edges cut SL's meshes: 18 triangles and 16 vertices a piece, what the viewer's log measured
// in crowds (16.1 vertices a cluster, 3.33 corners a vertex, 18 December 2026).
inline Mesh makePatchedTube(uint32_t rows, uint32_t columns, std::vector<asr::SkinWeights>& weights)
{
    constexpr uint32_t PATCH = 3;
    std::vector<asr::SkinWeights> wholeWeights;
    const Mesh whole = makeTube(rows, columns, wholeWeights);
    Mesh mesh;
    weights.clear();
    for (uint32_t row = 0; row < rows; row += PATCH)
    {
        for (uint32_t column = 0; column < columns; column += PATCH)
        {
            const uint32_t down = std::min(PATCH, rows - row);
            const uint32_t across = std::min(PATCH, columns - column);
            const uint32_t first = uint32_t(mesh.vertices.size());
            for (uint32_t y = 0; y <= down; ++y)
            {
                for (uint32_t x = 0; x <= across; ++x)
                {
                    const uint32_t source = (row + y) * (columns + 1) + column + x;
                    mesh.vertices.push_back(whole.vertices[source]);
                    weights.push_back(wholeWeights[source]);
                }
            }
            addGrid(mesh, down, across, first);
        }
    }
    return mesh;
}

// A coarser tube on the fine one's own vertices, as system avatar LODs share theirs: every
// step-th row and column of a tube of rows by columns.
inline std::vector<uint16_t> coarseTubeIndices(uint32_t rows, uint32_t columns, uint32_t rowStep, uint32_t columnStep)
{
    std::vector<uint16_t> indices;
    for (uint32_t row = 0; row + rowStep <= rows; row += rowStep)
    {
        for (uint32_t column = 0; column + columnStep <= columns; column += columnStep)
        {
            const uint16_t a = uint16_t(row * (columns + 1) + column);
            const uint16_t b = uint16_t(a + columnStep);
            const uint16_t c = uint16_t(a + rowStep * (columns + 1));
            const uint16_t d = uint16_t(c + columnStep);
            indices.insert(indices.end(), { a, c, b, b, c, d });
        }
    }
    return indices;
}

// The creature's morphs: a bulge round its middle, and a masked swell at its top that also
// moves its UVs. Binormals start as the normals, as the viewer starts them.
inline asr::MorphSetDesc creatureMorphs(const Mesh& tube)
{
    asr::MorphSetDesc set;
    asr::MorphTargetDesc bulge;
    asr::MorphTargetDesc swell;
    swell.masked = true;
    for (uint32_t i = 0; i < tube.vertices.size(); ++i)
    {
        const asr::SceneVertex& vertex = tube.vertices[i];
        set.positions.insert(set.positions.end(), vertex.position, vertex.position + 3);
        set.normals.insert(set.normals.end(), vertex.normal, vertex.normal + 3);
        set.binormals.insert(set.binormals.end(), vertex.normal, vertex.normal + 3);
        set.uvs.insert(set.uvs.end(), vertex.uv, vertex.uv + 2);
        const float z = vertex.position[2];
        const auto add = [&](asr::MorphTargetDesc& target, float amount, float uvShift)
        {
            target.vertices.push_back(i);
            for (int axis = 0; axis < 3; ++axis)
            {
                target.positions.push_back(vertex.normal[axis] * amount);
                target.normals.push_back(0.f);
                target.binormals.push_back(0.f);
            }
            target.uvs.insert(target.uvs.end(), { 0.f, uvShift });
        };
        if (z > 1.5f && z < 2.5f)
        {
            add(bulge, 0.25f * std::sin((z - 1.5f) * 3.1415927f), 0.f);
        }
        if (z > 3.2f)
        {
            add(swell, 0.2f, 0.1f);
        }
    }
    set.targets.push_back(std::move(bulge));
    set.targets.push_back(std::move(swell));
    return set;
}

// Three rows each: out = a * b.
inline void multiplyRows(const float a[12], const float b[12], float out[12])
{
    for (int row = 0; row < 3; ++row)
    {
        for (int column = 0; column < 4; ++column)
        {
            out[row * 4 + column] = a[row * 4] * b[column] + a[row * 4 + 1] * b[4 + column] + a[row * 4 + 2] * b[8 + column] +
                                    (column == 3 ? a[row * 4 + 3] : 0.f);
        }
    }
}

// The creature's skin: joint j rests at height j, so its inverse bind lowers by j.
inline asr::SkinDesc creatureSkin()
{
    asr::SkinDesc skin;
    for (uint32_t joint = 0; joint < CREATURE_JOINTS; ++joint)
    {
        const float rows[12] = { 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, -float(joint) };
        skin.matrices.insert(skin.matrices.end(), rows, rows + 12);
        skin.joints.push_back(uint16_t(joint));
    }
    return skin;
}

// Its joints at a time: a bend that runs up the chain, standing at x, y and turned by yaw.
inline void creaturePose(float seconds, float x, float y, float yaw, float phase, float out[CREATURE_JOINTS * 12])
{
    float placed[12] = { std::cos(yaw), -std::sin(yaw), 0.f, x, std::sin(yaw), std::cos(yaw), 0.f, y, 0.f, 0.f, 1.f, 0.f };
    for (uint32_t joint = 0; joint < CREATURE_JOINTS; ++joint)
    {
        const float angle = 0.45f * std::sin(2.f * seconds + phase + float(joint) * 0.9f);
        const float lift = joint == 0 ? 0.f : 1.f;
        const float local[12] = { 1.f, 0.f, 0.f, 0.f, 0.f, std::cos(angle), -std::sin(angle), 0.f, 0.f, std::sin(angle), std::cos(angle), lift };
        float next[12];
        multiplyRows(placed, local, next);
        std::copy(next, next + 12, placed);
        std::copy(placed, placed + 12, out + joint * 12);
    }
}

} // namespace asrtest

#ifdef ASR_HAS_DEVICE

#include "asrtexturequeue.h"
#include "asruilist.h"

#include <algorithm>

namespace asrtest
{

class TestCity
{
public:
    TestCity(asr::SceneQueue& scene, asr::TextureQueue& textures, bool street, bool contactTest = false, bool lake = false) : mScene(scene), mStreet(street), mContactTest(contactTest)
    {
        for (int axis = 0; axis < 3; ++axis)
        {
            mBoxFaces[axis * 2] = scene.addGeometry(build(makeBoxFace(axis, 1.f)));
            mBoxFaces[axis * 2 + 1] = scene.addGeometry(build(makeBoxFace(axis, -1.f)));
        }

        // Three LODs each, coarsest first, all packed in one box.
        const asr::GeometryBox unitBox{ { 0.f, 0.f, 0.f }, 1.f };
        uint32_t coarser = scene.addGeometry(build(makeSphere(6, 12), &unitBox));
        coarser = scene.addGeometry(build(makeSphere(12, 24), &unitBox), coarser, 40.f);
        mSphere = scene.addGeometry(build(makeSphere(24, 48), &unitBox), coarser, 14.f);
        mKnotMesh = makeKnot(180, 28);
        coarser = scene.addGeometry(build(makeKnot(45, 8), &unitBox));
        coarser = scene.addGeometry(build(makeKnot(90, 14), &unitBox), coarser, 40.f);
        mKnot = scene.addGeometry(build(mKnotMesh, &unitBox), coarser, 14.f);

        asr::MaterialDesc fence;
        fence.texture = checker(textures, 0, 256, 0x00FFFFFFu);
        mFence = scene.addMaterial(fence);
        // The same holes 20 times finer, half a millimetre: thinner than any shadow texel, as hair.
        fence.uvRow0[0] = 20.f;
        fence.uvRow1[1] = 20.f;
        mHair = scene.addMaterial(fence);

        for (uint32_t i = 0; i < MATERIALS; ++i)
        {
            asr::MaterialDesc material;
            material.color[0] = 0.55f + 0.45f * std::sin(i * 1.3f);
            material.color[1] = 0.55f + 0.45f * std::sin(i * 2.1f + 1.f);
            material.color[2] = 0.55f + 0.45f * std::sin(i * 0.7f + 2.f);
            material.texture = checker(textures, i, i == 1 ? 4096 : 256, 0xFFA0A0A0u);
            if (i == 0)
            {
                mGroundTexture = material.texture;
            }
            material.uvRow0[0] = 1.f + float(i % 3);
            material.uvRow1[1] = 1.f + float(i % 3);
            // LL's legacy materials, one kind in turn (the ground, 0, stays plain): a normal map
            // with a glossy highlight, an environment shine (shiny), fullbright.
            if (i != 0)
            {
                switch (i % 4)
                {
                case 1:
                    material.maps[asr::MATERIAL_MAP_NORMAL].texture = normalTiles(textures);
                    material.specular[0] = material.specular[1] = material.specular[2] = 1.f;
                    material.specular[3] = 0.6f;
                    break;
                case 2:
                    material.envIntensity = 0.5f; // shiny 2
                    break;
                case 3:
                    // Fullbright once, then LL's brightness and darkness bumps from the checker.
                    material.fullbright = i == 3;
                    material.glow = i == 3 ? 1.f : 0.f; // a glowing sign beside its unglowing twins (audit M6)
                    material.legacyBump = i == 3 ? asr::LEGACY_BUMP_NONE : i % 8 == 7 ? asr::LEGACY_BUMP_BRIGHTNESS : asr::LEGACY_BUMP_DARKNESS;
                    break;
                default:
                    // glTF metallic-roughness (audit M1): polished metal, rough metal, glossy
                    // dielectric with a normal map, in turn.
                    material.pbr = true;
                    material.linearColor = true;
                    material.glow = 1.f; // with no emission it must not glow, as pbrglowF.glsl
                    switch ((i / 4) % 3)
                    {
                    case 1:
                        material.metallic = 1.f;
                        material.roughness = 0.15f;
                        break;
                    case 2:
                        material.metallic = 1.f;
                        material.roughness = 0.6f;
                        break;
                    default:
                        material.metallic = 0.f;
                        material.roughness = 0.3f;
                        material.maps[asr::MATERIAL_MAP_NORMAL].texture = normalTiles(textures);
                        break;
                    }
                    break;
                }
            }
            mMaterials[i] = scene.addMaterial(material);
        }

        if (lake)
        {
            addLake(textures); // --lake: the water scene alone, no city
            return;
        }
        // The ground.
        place(mBoxFaces[4], mMaterials[0], 0.f, 0.f, 0.f, EXTENT * 2.2f, EXTENT * 2.2f, 1.f, false);
        addHills(scene, textures);
        if (mContactTest)
        {
            // --contact-test: small things on a platform 200 m up, where nothing else shades
            // them, for contact shadows: a 2 cm pole, a 3 cm cube, a 1 cm slab, a 10 cm ball,
            // and a 3 mm rod 2 cm above the platform, as a hair strand over skin.
            const float top = 200.1f;
            const auto box = [this](uint32_t material, float x, float y, float z, float sx, float sy, float sz)
            {
                for (uint32_t face = 0; face < 6; ++face)
                {
                    place(mBoxFaces[face], material, x, y, z, sx, sy, sz, false);
                }
            };
            box(mMaterials[0], 0.f, 0.f, top - 0.1f, 30.f, 30.f, 0.2f); // room for addShadowChecks()
            box(mMaterials[1], 0.f, 0.f, top + 0.25f, 0.02f, 0.02f, 0.5f);
            box(mMaterials[1], 0.3f, 0.f, top + 0.015f, 0.03f, 0.03f, 0.03f);
            box(mMaterials[1], -0.3f, 0.2f, top + 0.005f, 0.4f, 0.3f, 0.01f);
            box(mMaterials[1], 0.f, -0.3f, top + 0.02f, 0.4f, 0.003f, 0.003f);
            place(mSphere, mMaterials[1], 0.f, 0.4f, top + 0.1f, 0.1f, 0.1f, 0.1f, false);
            // A sheet with holes 3 cm up, as hair over skin: its shadow comes from the opacity map.
            place(mBoxFaces[4], mHair, 0.4f, 0.4f, top + 0.03f, 0.4f, 0.4f, 0.002f, false, asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_MASKED);
        }

        uint32_t random = 12345;
        const auto next = [&random]() { random = random * 1664525u + 1013904223u; return (random >> 16) / 65536.f; };
        const uint32_t side = uint32_t(std::sqrt(float(OBJECTS)));
        for (uint32_t i = 0; i < OBJECTS; ++i)
        {
            const float x = (float(i % side) / side - 0.5f) * EXTENT * 2.f + next() * 3.f;
            const float y = (float(i / side) / side - 0.5f) * EXTENT * 2.f + next() * 3.f;
            const uint32_t material = mMaterials[i % MATERIALS];
            const float kind = next();
            if (kind < 0.04f)
            {
                // A standing sheet: seen from both sides, and every other one has holes.
                const bool holes = kind < 0.02f;
                const float width = 2.f + next() * 6.f;
                const float height = 2.f + next() * 6.f;
                place(mBoxFaces[0], holes ? mFence : material, x, y, height * 0.5f + 0.5f, 1.f, width, height, false,
                      asr::INSTANCE_DOUBLE_SIDED | (holes ? asr::INSTANCE_MASKED : 0));
            }
            else if (kind < 0.8f)
            {
                const float height = 0.5f + next() * next() * 18.f;
                const float width = 0.5f + next() * 3.f;
                const float depth = 0.5f + next() * 3.f;
                for (uint32_t face = 0; face < 6; ++face)
                {
                    place(mBoxFaces[face], material, x, y, height * 0.5f + 0.5f, width, depth, height, false);
                }
            }
            else if (kind < 0.92f)
            {
                const float size = 0.4f + next() * 2.f;
                const bool moves = (i % 4) == 0;
                const uint32_t instance = place(mSphere, material, x, y, size + 0.5f, size, size, size, moves);
                if (moves)
                {
                    mMoving.push_back({ instance, mSphere, material, x, y, size + 0.5f, size, next() * TWO_PI });
                }
            }
            else
            {
                const float size = 1.f + next() * 3.f;
                place(mKnot, material, x, y, size + 0.6f, size, size, size, false);
            }
            ++mObjects;
        }
        // A short-lived mesh, replaced now and then, so memory is reused under load.
        mReplaced = 0;
        mSwapGeometry = scene.addGeometry(build(mKnotMesh));
        mSwapInstance = place(mSwapGeometry, mMaterials[1], 0.f, 0.f, 30.f, 12.f, 12.f, 12.f, false);

        // Creatures in two rings either side of the street walk: skinned tubes with two LODs,
        // each with a box held at its tip, posed by this thread and carried on by the GPU.
        std::vector<asr::SkinWeights> fineWeights;
        Mesh fineTube = makeTube(64, 24, fineWeights);
        Mesh roughTube = fineTube;
        roughTube.indices = coarseTubeIndices(64, 24, 8, 3);
        // An unweighted coarsest neighbour must not remove the weighted tube.
        const uint32_t unweightedTubeId = scene.addGeometry(build(roughTube, &CREATURE_BOX));
        const uint32_t roughTubeId = scene.addGeometry(build(roughTube, &CREATURE_BOX, fineWeights.data()), unweightedTubeId, 60.f);
        mTube = scene.addGeometry(build(fineTube, &CREATURE_BOX, fineWeights.data()), roughTubeId, 30.f);
        mSkin = scene.addSkin(creatureSkin());
        mMorphSet = scene.addMorphSet(creatureMorphs(fineTube));

        // Two tints of glass, for the panes, spheres and creatures Mac OIT draws.
        asr::MaterialDesc glass;
        glass.color[0] = 0.55f;
        glass.color[1] = 0.8f;
        glass.color[2] = 1.f;
        glass.color[3] = 0.3f;
        const uint32_t glassMaterial = scene.addMaterial(glass);
        asr::MaterialDesc amber = glass;
        amber.color[0] = 1.f;
        amber.color[1] = 0.65f;
        amber.color[2] = 0.25f;
        amber.color[3] = 0.55f;
        mAmber = scene.addMaterial(amber);
        mSwellSize = 0;
        for (const asr::SceneVertex& vertex : fineTube.vertices)
        {
            mSwellSize += vertex.position[2] > 3.2f ? 1 : 0;
        }
        // A few now and the rest while it runs, as avatars arrive, so the skin tables grow
        // under load. Reserved, so adding one never moves the others.
        mCreatures.reserve(CREATURES);
        while (mCreatures.size() < FIRST_CREATURES)
        {
            arriveCreature(0.f);
        }

        // Transparency, through Mac OIT: stacks of six glass panes across the street walk,
        // more layers than it keeps exact, so its moment tail is used too, and tinted spheres.
        constexpr uint32_t STACKS = 12;
        constexpr uint32_t PANES = 6;
        for (uint32_t stack = 0; stack < STACKS; ++stack)
        {
            const float angle = (float(stack) + 0.3f) / STACKS * TWO_PI;
            const float radial[2] = { std::cos(angle), std::sin(angle) };
            const float along[2] = { -radial[1], radial[0] };
            for (uint32_t pane = 0; pane < PANES; ++pane)
            {
                // Face 0's normal is x: x goes along the walk, y across it, z up.
                const float x = radial[0] * 70.f + along[0] * 0.5f * float(pane);
                const float y = radial[1] * 70.f + along[1] * 0.5f * float(pane);
                asr::InstanceDesc desc;
                desc.geometry = mBoxFaces[0];
                desc.material = pane % 2 == 0 ? glassMaterial : mAmber;
                desc.flags = asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_BLENDED;
                const float rows[12] = { along[0], radial[0] * 5.f, 0.f, x, along[1], radial[1] * 5.f, 0.f, y, 0.f, 0.f, 3.f, 2.f };
                std::copy(rows, rows + 12, desc.objectToWorld);
                scene.addInstance(desc);
                ++mInstances;
            }
        }
        for (uint32_t i = 0; i < 200; ++i)
        {
            const float x = (next() - 0.5f) * EXTENT * 2.f;
            const float y = (next() - 0.5f) * EXTENT * 2.f;
            const float size = 1.f + next() * 3.f;
            place(mSphere, i % 2 == 0 ? glassMaterial : mAmber, x, y, size + 3.f, size, size, size, false, asr::INSTANCE_BLENDED);
        }
    }

    bool skyView = false; // --sky-view
    // --look-moon: a still camera above the city, turned towards this direction with this
    // vertical field of view (radians); 0 for none.
    float lookDirection[3]{};
    float lookFov = 0.f;
    // --camera: a still camera at fixedEye looking at fixedTarget, for close-ups that repeat.
    bool fixedCamera = false;
    float fixedEye[3]{};
    float fixedTarget[3]{};
    float fixedTurn = 0.f; // --camera-turn DEGREES: the swing's half width, one swing a second
    bool cameraFlip = false; // --camera-flip: at the sky but one frame in four, so each view at the target is a first one
    mutable uint32_t mFlips = 0;
    static inline float sMirrorDistance = 0.f; // --mirror-test M: the wall's distance
    static inline float sGlassAlpha = 0.4f; // --glass-alpha A: the --glass-test pane's colour alpha
    static inline float sGlassGap = 1.5f;   // --glass-gap M: the --glass-test wall's distance behind the pane
    static inline float sGlassView = 0.f;   // --glass-view M: the --glass-test camera M in front of the wall, facing it (0: beside it)
    static inline float sGlassWallAlpha = 0.f; // --glass-wall-alpha A: the wall glass too, of this alpha (0 opaque wall)

    asr::SceneCamera3D camera(float seconds, uint32_t width, uint32_t height) const
    {
        const float aspect = float(width) / float(std::max(height, 1u));
        if (fixedCamera && fixedTurn != 0.f)
        {
            // --camera-turn: the eye stays, the view swings left and right, as a viewer pan.
            const float angle = fixedTurn * 3.14159265f / 180.f * std::sin(seconds * 3.14159265f);
            const float dx = fixedTarget[0] - fixedEye[0], dy = fixedTarget[1] - fixedEye[1];
            const float c = std::cos(angle), sn = std::sin(angle);
            const float target[3] = { fixedEye[0] + dx * c - dy * sn, fixedEye[1] + dx * sn + dy * c, fixedTarget[2] };
            return asr::makeCamera(fixedEye, target, 1.05f, aspect, 0.05f);
        }
        if (fixedCamera)
        {
            if (cameraFlip && ++mFlips % 4 != 0)
            {
                const float up[3] = { fixedEye[0] + 1.f, fixedEye[1], fixedEye[2] + 2.f };
                return asr::makeCamera(fixedEye, up, 1.05f, aspect, 0.05f);
            }
            return asr::makeCamera(fixedEye, fixedTarget, 1.05f, aspect, 0.05f);
        }
        if (lookFov > 0.f)
        {
            const float eye[3] = { 0.f, 0.f, 150.f }; // above the city, so nothing stands in front
            const float target[3] = { eye[0] + lookDirection[0] * 100.f, eye[1] + lookDirection[1] * 100.f, eye[2] + lookDirection[2] * 100.f };
            return asr::makeCamera(eye, target, lookFov, aspect, 0.1f);
        }
        if (skyView)
        {
            // From outside the city, across it to the horizon: the city fills the bottom half
            // up to 300 m away, the sky the top, as the sun and moon come round.
            const float turn = seconds * 0.08f;
            const float eye[3] = { std::cos(turn) * 170.f, std::sin(turn) * 170.f, 25.f };
            const float target[3] = { -std::cos(turn) * 170.f, -std::sin(turn) * 170.f, 25.f };
            return asr::makeCamera(eye, target, 1.05f, aspect, 0.1f);
        }
        if (mStreet)
        {
            // Walking between the buildings, where nearly everything hides something.
            const float walk = seconds * 0.05f;
            const float eye[3] = { std::cos(walk) * 70.f, std::sin(walk) * 70.f, 1.8f };
            const float target[3] = { std::cos(walk + 0.2f) * 70.f, std::sin(walk + 0.2f) * 70.f, 2.5f };
            return asr::makeCamera(eye, target, 1.05f, aspect, 0.1f);
        }
        const float angle = seconds * 0.12f;
        const float eye[3] = { std::cos(angle) * 120.f, std::sin(angle) * 120.f, 40.f + 20.f * std::sin(seconds * 0.3f) };
        const float target[3] = { std::cos(angle + 0.8f) * 30.f, std::sin(angle + 0.8f) * 30.f, 6.f };
        return asr::makeCamera(eye, target, 1.05f, aspect, 0.1f);
    }

    // --overlay: selections as above, and two HUD knots in HUD space (X away from the
    // camera, Y left, Z up), an opaque selected one and a blended one in front of it.
    void showOverlays()
    {
        mOverlays = true;
        mScene.addInstance(instanceDesc(mKnot, mMaterials[2], 0.f, 0.25f, 0.2f, 0.12f, 0.12f, 0.12f, asr::INSTANCE_HUD | asr::instanceOutline(asr::SELECTION_COLOR_ROOT)));
        asr::InstanceDesc blended = instanceDesc(mKnot, mMaterials[3], -0.2f, 0.2f, 0.18f, 0.1f, 0.1f, 0.1f, asr::INSTANCE_HUD | asr::INSTANCE_BLENDED);
        blended.hudDepth = -0.2f; // its centre along the HUD camera's axis
        mScene.addInstance(blended);
    }

    // HUD space to clip for showOverlays(): orthographic, a unit high, Y down, reversed depth.
    static void hudViewProjection(float aspect, float matrix[16])
    {
        const float m[16] = { 0.f, 0.f, -0.25f, 0.f,  -2.f / aspect, 0.f, 0.f, 0.f,  0.f, -2.f, 0.f, 0.f,  0.f, 0.f, 0.5f, 1.f };
        std::memcpy(matrix, m, sizeof(m));
    }

    // --calm: only the camera and the walking creatures move, so any flicker in the window is
    // the renderer's, not the stress the scene puts on it.
    bool calm = false;

    // --contact-test, beside its platform's small things, for the doc's shadow checks
    // (ayanestorm-otherviewer-shadow-comparison-2026-11-28.md section 15), lit by `sun`:
    // - tubes 6 m up-sun of `tubeSpot`, outside a camera looking straight down on it, whose
    //   shadows cross it: one LOD only, a coarse LOD collapsed to 8 triangles, and two LODs.
    // - at `cardSpot`, 0.5 m up: a 50% blended card, with a box on its side edge that
    //   comes and goes every half second (dirty tiles next to clean ones), and two masked
    //   cards of colour alpha 0.6: cutoff 0.7 (shown nowhere, no shadow) and 0.3 (solid);
    //   beyond them, the same two with TEXTURE alpha 0.6 and colour alpha 1.
    // - at `canopySpot`, 9 m down-sun: the shadow of a 3 m blended canopy 8 m up, leaves of
    //   alpha 0.8 with gaps, as a tree's over an avatar (wide opacity penumbra).
    // --closeup BODY: a close-up of a human body for the sun shadows (doc/ayanestorm-new-
    // renderer-shadows-rebuild.md), on --contact-test's platform: the body (loadBody()) facing
    // the sun, and, for a bald body, 8 hair locks of soft-alpha strands hanging beside the face
    // over the shoulders. Body and hair sway a few millimetres every frame (updateCloseup()),
    // caster and receiver moving together as an avatar's. `camera` gets an eye 0.35 m in front
    // of the upper chest and its target. `scale`: metres per unit of the file (loadBody()).
    // `hairPath` and `hairTexture` (--closeup-hair): a hair mesh in metres, crown up, facing as
    // the body file does, and its square texture as raw RGBA, in place of the locks: its crown
    // 1 cm over the head's top, centred on the head, masked at 0.5 as SL hair often is.
    // False when the body or a given hair cannot be read.
    bool addCloseup(asr::TextureQueue& textures, const float sun[3], const std::string& bodyPath, float scale, const std::string& hairPath,
                    const std::string& hairTexture, float camera[6])
    {
        const float top = 200.1f;
        const float flatLength = std::max(std::sqrt(sun[0] * sun[0] + sun[1] * sun[1]), 1e-6f);
        const float f[2] = { sun[0] / flatLength, sun[1] / flatLength }; // the avatar faces the sun
        const float s[2] = { -f[1], f[0] };
        std::copy(f, f + 2, mCloseFront);
        std::copy(s, s + 2, mCloseSide);
        mCloseBase[0] = -10.f;
        mCloseBase[1] = 10.f;
        mCloseBase[2] = top;

        asr::MaterialDesc hair;
        hair.texture = hairStrands(textures);
        hair.alphaCutoff = 0.5f;
        mCloseHair = mScene.addMaterial(hair);

        // The body, standing on the platform, its skin one plain colour.
        Mesh body;
        bool bald = false;
        if (!loadBody(bodyPath, f, scale, body, bald))
        {
            return false;
        }
        float low[3] = { 1e30f, 1e30f, 1e30f }, high[3] = { -1e30f, -1e30f, -1e30f };
        for (const asr::SceneVertex& vertex : body.vertices)
        {
            for (int i = 0; i < 3; ++i)
            {
                low[i] = std::min(low[i], vertex.position[i]);
                high[i] = std::max(high[i], vertex.position[i]);
            }
        }
        mCloseHeight = high[2];
        // The head and the upper chest found in the mesh, whatever its pose and origin: the mean
        // of the vertices in a height band, and the chest's most forward point.
        const auto band = [&](float from, float to, float centre[2], float& forward)
        {
            double sum[2] = { 0.0, 0.0 };
            uint32_t count = 0;
            for (const asr::SceneVertex& vertex : body.vertices)
            {
                if (vertex.position[2] >= from && vertex.position[2] <= to)
                {
                    sum[0] += vertex.position[0];
                    sum[1] += vertex.position[1];
                    ++count;
                }
            }
            centre[0] = count ? float(sum[0] / count) : 0.f;
            centre[1] = count ? float(sum[1] / count) : 0.f;
            forward = 0.f;
            for (const asr::SceneVertex& vertex : body.vertices)
            {
                if (vertex.position[2] >= from && vertex.position[2] <= to)
                {
                    forward = std::max(forward, (vertex.position[0] - centre[0]) * f[0] + (vertex.position[1] - centre[1]) * f[1]);
                }
            }
        };
        float chest[2], chestFront = 0.f, headFront = 0.f;
        band(mCloseHeight - 0.42f, mCloseHeight - 0.34f, chest, chestFront);
        band(mCloseHeight - 0.2f, mCloseHeight, mCloseHead, headFront);
        const asr::GeometryBox box{ { 0.5f * (low[0] + high[0]), 0.5f * (low[1] + high[1]), 0.5f * (low[2] + high[2]) },
                                    0.5f * std::max({ high[0] - low[0], high[1] - low[1], high[2] - low[2] }) };
        mCloseBody = mScene.addGeometry(build(body, &box));
        asr::MaterialDesc skin;
        skin.texture = filled(textures, 4, [](uint32_t, uint32_t) { return 0xFF5A82B4u; }); // a warm skin tone, ABGR
        mCloseSkin = mScene.addMaterial(skin);
        mCloseBodyInstance = mScene.addInstance(instanceDesc(mCloseBody, mCloseSkin, mCloseBase[0], mCloseBase[1], mCloseBase[2], 1.f, 1.f, 1.f, 0));
        if (!hairPath.empty())
        {
            std::vector<Mesh> hairMeshes(1);
            bool unused = false;
            std::vector<uint32_t> pixels;
            if (FILE* file = std::fopen(hairTexture.c_str(), "rb"))
            {
                std::fseek(file, 0, SEEK_END);
                pixels.resize(size_t(std::ftell(file)) / 4);
                std::fseek(file, 0, SEEK_SET);
                pixels.resize(std::fread(pixels.data(), 4, pixels.size(), file));
                std::fclose(file);
            }
            const uint32_t side = uint32_t(std::sqrt(double(pixels.size())));
            Mesh last;
            if (side == 0 || side * side != pixels.size() || !loadBody(hairPath, f, 1.f, last, unused, &hairMeshes))
            {
                return false;
            }
            hairMeshes.front() = std::move(last); // the first slot was a placeholder
            std::rotate(hairMeshes.begin(), hairMeshes.begin() + 1, hairMeshes.end());
            // Its top 15 cm, centred on the head's top band; its crown 1 cm over the head. The
            // crown is taken from the bulk (99.5 % of vertices below it): an exported hair can
            // carry a few stray points far off (96 at its origin, 60 cm over the crown).
            std::vector<float> heights;
            for (const Mesh& mesh : hairMeshes)
            {
                for (const asr::SceneVertex& vertex : mesh.vertices)
                {
                    heights.push_back(vertex.position[2]);
                }
            }
            if (heights.empty())
            {
                return false;
            }
            const size_t crown = std::min(heights.size() - 1, size_t(double(heights.size()) * 0.995));
            std::nth_element(heights.begin(), heights.begin() + crown, heights.end());
            const float hairTop = heights[crown];
            // Fitted as a cap: the head and the hair measured across the same band, 5 to 10 cm
            // below their tops, by their boxes (strands hanging on one side move no box centre),
            // and the hair scaled so that band is the head's plus 1 cm each side.
            const auto boxOf = [](const auto& vertices, float from, float to, float low[2], float high[2])
            {
                for (const asr::SceneVertex& vertex : vertices)
                {
                    if (vertex.position[2] >= from && vertex.position[2] <= to)
                    {
                        for (int i = 0; i < 2; ++i)
                        {
                            low[i] = std::min(low[i], vertex.position[i]);
                            high[i] = std::max(high[i], vertex.position[i]);
                        }
                    }
                }
            };
            float headLow[2] = { 1e30f, 1e30f }, headHigh[2] = { -1e30f, -1e30f };
            boxOf(body.vertices, mCloseHeight - 0.015f, mCloseHeight, headLow, headHigh);
            float hairLow[2] = { 1e30f, 1e30f }, hairHigh[2] = { -1e30f, -1e30f };
            for (const Mesh& mesh : hairMeshes)
            {
                boxOf(mesh.vertices, hairTop - 0.015f, hairTop, hairLow, hairHigh);
            }
            // Authored at human size: a width fit is fooled by volume swept to one side from the
            // crown down (a 26 cm band 1 to 4 cm under it), so the scale stays as made.
            mCloseHairScale = 1.f;
            for (int i = 0; i < 2; ++i)
            {
                mCloseHairOffset[i] = 0.5f * (headLow[i] + headHigh[i]) - mCloseHairScale * 0.5f * (hairLow[i] + hairHigh[i]);
            }
            mCloseHairOffset[2] = mCloseHeight + 0.01f - mCloseHairScale * hairTop;
            printf("closeup hair: scale %.3f, head band %.3f x %.3f m, hair band %.3f x %.3f m\n", mCloseHairScale, headHigh[0] - headLow[0],
                   headHigh[1] - headLow[1], hairHigh[0] - hairLow[0], hairHigh[1] - hairLow[1]);
            asr::MaterialDesc strands;
            strands.texture = filled(textures, side, [&pixels, side](uint32_t x, uint32_t y) { return pixels[size_t(y) * side + x]; });
            strands.alphaCutoff = 0.5f;
            mCloseHairMaterial = mScene.addMaterial(strands);
            for (const Mesh& mesh : hairMeshes)
            {
                if (!mesh.indices.empty())
                {
                    mCloseHairMeshes.push_back(mScene.addGeometry(build(mesh)));
                    mCloseHairInstances.push_back(mScene.addInstance(instanceDesc(mCloseHairMeshes.back(), mCloseHairMaterial, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 0)));
                }
            }
        }
        mCloseLocksOn = bald && hairPath.empty();
        for (uint32_t lock = 0; lock < CLOSE_LOCKS && bald; ++lock)
        {
            for (uint32_t face = 0; face < 6; ++face)
            {
                mCloseLocks[lock][face] = mScene.addInstance(instanceDesc(mBoxFaces[face], mCloseHair, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 0));
            }
        }
        updateCloseup(0.f);

        // The upper chest: about 38 cm under the top of the head, at its most forward point.
        for (int i = 0; i < 2; ++i)
        {
            camera[3 + i] = mCloseBase[i] + chest[i] + f[i] * chestFront;
            camera[i] = camera[3 + i] + f[i] * 0.35f;
        }
        camera[5] = mCloseBase[2] + mCloseHeight - 0.38f;
        camera[2] = camera[5] + 0.04f;
        return sBladePath.empty() || addBlades(textures, f, s, camera);
    }

    // --blade OBJ DIR (audit M1): a blade lying flat at waist height in front of the body, in
    // four rows 15 cm apart: sets 0, 1 and 2 as metal, then set 2 as a dielectric (the same
    // maps, metallic 0). DIR holds square raw RGBA files colorN.rgba, normalN.rgba and,
    // optionally, ormN.rgba (glTF's packed occlusion, roughness, metal), N 0 to 2. Without an
    // ORM map the rows are polished (roughness 0.15), hammered (0.4) and 0.25. Its camera
    // looks down on them from in front.
    bool addBlades(asr::TextureQueue& textures, const float f[2], const float s[2], float camera[6])
    {
        const auto raw = [&textures](const std::string& path) -> uint32_t
        {
            std::vector<uint32_t> pixels;
            if (FILE* file = std::fopen(path.c_str(), "rb"))
            {
                std::fseek(file, 0, SEEK_END);
                pixels.resize(size_t(std::ftell(file)) / 4);
                std::fseek(file, 0, SEEK_SET);
                pixels.resize(std::fread(pixels.data(), 4, pixels.size(), file));
                std::fclose(file);
            }
            const uint32_t side = uint32_t(std::sqrt(double(pixels.size())));
            if (side == 0 || side * side != pixels.size())
            {
                return 0;
            }
            return filled(textures, side, [&pixels, side](uint32_t x, uint32_t y) { return pixels[size_t(y) * side + x]; });
        };
        // OBJ "sphere": the scene's sphere, 12 cm across, in place of a mesh.
        const bool spheres = sBladePath == "sphere";
        std::vector<uint32_t> geometries;
        if (spheres)
        {
            geometries.push_back(mSphere);
        }
        else
        {
            std::vector<Mesh> meshes(1);
            Mesh last;
            bool unused = false;
            if (!loadBody(sBladePath, f, 0.065f, last, unused, &meshes)) // 13.9 units: about 90 cm
            {
                return false;
            }
            meshes.front() = std::move(last);
            for (const Mesh& mesh : meshes)
            {
                if (!mesh.indices.empty())
                {
                    geometries.push_back(mScene.addGeometry(build(mesh)));
                }
            }
        }
        // A fifth row, the control: set 2's colour and normal maps as a plain legacy material,
        // whose diffuse the dielectric row should match away from its highlight.
        const float metallic[5] = { 1.f, 1.f, 1.f, 0.f, 0.f };
        const float roughness[5] = { 0.15f, 0.4f, 0.25f, 0.25f, 1.f };
        float centre[3] = {};
        for (uint32_t i = 0; i < 5; ++i)
        {
            const uint32_t set = std::min(i, 2u);
            asr::MaterialDesc material;
            material.texture = raw(sBladeDir + "/color" + std::to_string(set) + ".rgba");
            material.maps[asr::MATERIAL_MAP_NORMAL].texture = raw(sBladeDir + "/normal" + std::to_string(set) + ".rgba");
            if (material.texture == 0 || material.maps[asr::MATERIAL_MAP_NORMAL].texture == 0)
            {
                return false;
            }
            material.pbr = true;
            material.linearColor = true;
            material.metallic = metallic[i];
            material.roughness = roughness[i];
            // ormN.rgba, when there: glTF's occlusion, roughness and metal maps, the factors 1
            // (the dielectric copy keeps metallic 0).
            material.maps[asr::MATERIAL_MAP_SPECULAR].texture = raw(sBladeDir + "/orm" + std::to_string(set) + ".rgba");
            if (material.maps[asr::MATERIAL_MAP_SPECULAR].texture != 0)
            {
                material.roughness = 1.f;
            }
            if (i == 4)
            {
                material.pbr = false;
                material.linearColor = false;
                material.maps[asr::MATERIAL_MAP_SPECULAR].texture = 0;
            }
            const uint32_t id = mScene.addMaterial(material);
            // The loader lays a mesh's length across the body (along s): rows along f. Spheres
            // stand in a line across instead.
            const float row = spheres ? 0.8f : 0.6f + 0.15f * float(i);
            const float across = spheres ? 0.16f * (float(i) - 2.f) : 0.f;
            const float at[3] = { mCloseBase[0] + f[0] * row + s[0] * across, mCloseBase[1] + f[1] * row + s[1] * across, mCloseBase[2] + 1.0f };
            const float size = spheres ? 0.06f : 1.f;
            for (const uint32_t geometry : geometries)
            {
                place(geometry, id, at[0], at[1], at[2], size, size, size, false);
            }
            for (int k = 0; k < 3; ++k)
            {
                centre[k] += at[k] * 0.2f;
            }
        }
        for (int k = 0; k < 3; ++k)
        {
            camera[3 + k] = centre[k];
        }
        camera[0] = centre[0] + f[0] * (spheres ? 0.7f : 0.8f);
        camera[1] = centre[1] + f[1] * (spheres ? 0.7f : 0.8f);
        camera[2] = centre[2] + (spheres ? 0.15f : 0.6f);
        printf("blades --camera %.3f %.3f %.3f %.3f %.3f %.3f\n", camera[0], camera[1], camera[2], camera[3], camera[4], camera[5]);
        return true;
    }

    // --pbr-grid (PBR audit): white spheres 1 m across, 300 m up in empty air, in two blocks
    // 12 m apart along x, the first lit by a point light beside the camera, the second by a
    // projector shining along +y with ambiance. Each block: rows metallic 0, 0.5, 1 (top to
    // bottom) by columns roughness 0.02, 0.2, 0.6, 1, then a row of legacy matte, legacy
    // glossy, masked PBR and blended PBR (metallic 0, roughness 0.2, alpha 0.5). Fills lights;
    // prints the camera to pass with --camera. Use at night: --sun-elevation -10.
    // Soft edges for the close-up locks and the blended waterline card.
    static uint32_t hairStrands(asr::TextureQueue& textures)
    {
        return filled(textures, 256, [](uint32_t x, uint32_t y)
        {
            float alpha = 0.f;
            for (uint32_t k = 0; k < 40; ++k)
            {
                const float centre = std::fmod(float(k) * 6.37f + 3.f * std::sin(float(y) * 0.031f + float(k)), 256.f);
                const float width = 0.6f + float((k * 7u) % 4u) * 0.5f;
                const float d = std::abs(float(x) - centre);
                alpha = std::max(alpha, std::clamp(1.f - (d - width) / 1.2f, 0.f, 1.f));
            }
            return (uint32_t(alpha * 255.f + 0.5f) << 24) | 0x00182430u; // dark brown
        });
    }

    // --lake: a sand bed past the city's ground, for water at height 0: a beach 1.5 m above it
    // at x = 250, down to 10 m deep at x = 370, small sand ripples, rocks at several depths.
    // SL terrain (classic layers by height, as addHills): a land strip 3 m above the water at
    // x = 250, the waterline near x = 266, down to 10 m deep at x = 410.
    static float lakeHeight(float x, float y)
    {
        const float d = std::min(std::max((x - 250.f) / 160.f, 0.f), 1.f);
        return 3.f - 13.f * std::pow(d, 0.6f) + 0.15f * std::sin(x * 0.9f + std::sin(y * 0.3f)) + 0.8f * std::sin(y * 0.05f) * d;
    }

    void addLake(asr::TextureQueue& mTextures)
    {
        constexpr uint32_t PATCHES = 10, SIZE = 8;
        constexpr float SPACING = 2.f; // SL's region height spacing
        constexpr float WIDTH = PATCHES * SIZE * SPACING;
        const float origin[3] = { 250.f, -WIDTH * 0.5f, 0.f };

        // Layers by height as SL's classic terrain: 0 sand under and at the water, 1 dirt,
        // 2 grass, 3 rock. Flat colours until SL ground textures are given.
        const uint32_t layerColours[4] = { 0xFF5C88A8u, 0xFF3A5870u, 0xFF2E6A48u, 0xFF6A6A70u }; // ABGR
        asr::TerrainDesc terrain;
        for (uint32_t i = 0; i < asr::TERRAIN_LAYERS; ++i)
        {
            // SL's default terrain textures if put beside the exe (lake/dirt.rgba ...: 256 x 256
            // raw RGBA; Linden Lab's, so kept out of the repo), else the checkers.
            static const char* const NAMES[4] = { "lake/dirt.rgba", "lake/grass.rgba", "lake/mountain.rgba", "lake/rock.rgba" };
            std::vector<uint32_t> raw(256 * 256);
            FILE* file = std::fopen(NAMES[i], "rb");
            const bool loaded = file && std::fread(raw.data(), sizeof(uint32_t), raw.size(), file) == raw.size();
            if (file)
            {
                std::fclose(file);
            }
            const uint32_t texture = loaded ? filled(mTextures, 256, [&](uint32_t x, uint32_t y) { return raw[y * 256 + x]; })
                                            : checker(mTextures, 20 + i, 128, layerColours[i]);
            terrain.layers[i].texture = asr::uiTextureBits(texture, asr::UISampler::LinearWrap);
            terrain.layers[i].uvRow0[0] = 1.f / 12.f; // RenderTerrainScale
            terrain.layers[i].uvRow1[1] = 1.f / 12.f;
        }
        terrain.ramp = asr::uiTextureBits(ramp(mTextures), asr::UISampler::LinearClamp);
        const asr::GeometryBox box{ { WIDTH * 0.5f, WIDTH * 0.5f, -4.f }, WIDTH * 0.5f };
        asr::MaterialDesc material;
        material.terrain = mScene.addTerrain(terrain);
        for (uint32_t axis = 0; axis < 3; ++axis)
        {
            material.planarScale[axis] = box.scale;
            material.planarOffset[axis] = box.center[axis];
        }
        const uint32_t terrainMaterial = mScene.addMaterial(material);

        constexpr uint32_t POINTS = SIZE + 1;
        std::vector<float> heights(POINTS * POINTS), normals(POINTS * POINTS * 3), blends(POINTS * POINTS * 2);
        std::vector<asr::SceneVertex> vertices;
        std::vector<uint16_t> indices;
        for (uint32_t py = 0; py < PATCHES; ++py)
        {
            for (uint32_t px = 0; px < PATCHES; ++px)
            {
                asr::TerrainGrid grid;
                grid.size = SIZE;
                grid.origin[0] = px * SIZE * SPACING;
                grid.origin[1] = py * SIZE * SPACING;
                grid.spacing = SPACING;
                for (uint32_t y = 0; y < POINTS; ++y)
                {
                    for (uint32_t x = 0; x < POINTS; ++x)
                    {
                        const uint32_t at = y * POINTS + x;
                        const float wx = origin[0] + grid.origin[0] + x * SPACING, wy = origin[1] + grid.origin[1] + y * SPACING;
                        heights[at] = lakeHeight(wx, wy);
                        float n[3] = { lakeHeight(wx - 1.f, wy) - lakeHeight(wx + 1.f, wy), lakeHeight(wx, wy - 1.f) - lakeHeight(wx, wy + 1.f), 2.f };
                        const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                        for (uint32_t axis = 0; axis < 3; ++axis)
                        {
                            normals[at * 3 + axis] = n[axis] / length;
                        }
                        blends[at * 2] = std::min(std::max((heights[at] - 0.4f) * 1.2f + 0.3f * std::sin(wy * 0.4f), 0.f), 3.f);
                        blends[at * 2 + 1] = 0.5f + 0.5f * std::sin(wx * 0.13f + wy * 0.29f);
                    }
                }
                grid.heights = heights.data();
                grid.normals = normals.data();
                grid.blends = blends.data();
                uint32_t coarser = 0;
                const float coarserAt[4] = { 0.f, 2.f / 0.15f, 4.f / 0.15f, 8.f / 0.15f }; // as the viewer's, which terrainMorphed() assumes
                for (int lod = 3; lod >= 0; --lod)
                {
                    asr::buildTerrainLod(grid, 1u << lod, vertices, indices);
                    coarser = mScene.addGeometry(asr::buildGeometry(vertices.data(), uint32_t(vertices.size()), indices.data(), uint32_t(indices.size()), &box), coarser,
                                                 coarserAt[lod + 1 < 4 ? lod + 1 : 3]);
                }
                asr::InstanceDesc desc = instanceDesc(coarser, terrainMaterial, origin[0], origin[1], origin[2], 1.f, 1.f, 1.f);
                const float half = SIZE * SPACING * 0.5f;
                desc.lodCenter[0] = origin[0] + grid.origin[0] + half;
                desc.lodCenter[1] = origin[1] + grid.origin[1] + half;
                desc.lodCenter[2] = lakeHeight(desc.lodCenter[0], desc.lodCenter[1]);
                desc.lodSize = half * 1.4142f;
                ++mInstances;
                mScene.addInstance(desc);
            }
        }
        auto bedHeight = lakeHeight;
        asr::MaterialDesc rock;
        rock.pbr = rock.linearColor = true;
        rock.roughness = 0.8f;
        rock.color[0] = 0.32f, rock.color[1] = 0.3f, rock.color[2] = 0.28f, rock.color[3] = 1.f;
        const uint32_t rockMaterial = mScene.addMaterial(rock);
        const float rocks[][4] = { { 262.f, -8.f, 1.2f, 1.4f }, { 275.f, 6.f, 1.5f, 1.f }, { 290.f, -4.f, 2.f, 1.8f }, { 305.f, 10.f, 2.5f, 1.2f }, { 320.f, -12.f, 3.f, 2.5f } };
        for (const float* r : rocks)
        {
            place(mSphere, rockMaterial, r[0], r[1], bedHeight(r[0], r[1]), r[2], r[2] * 0.8f, r[3], false);
        }
        // Impact foam: a broken waterline and a narrow gap off the wake route.
        place(mSphere, rockMaterial, 274.f, 24.f, -0.5f, 1.65f, 1.3f, 1.55f, false);
        place(mSphere, rockMaterial, 273.f, 25.2f, -0.4f, 0.9f, 1.2f, 0.95f, false);
        place(mSphere, rockMaterial, 274.8f, 21.7f, -0.5f, 0.8f, 0.7f, 0.9f, false);
        // A pier out from the shore, for the planar reflection (W2): posts from the bed up past
        // the water, a deck over it, the last post red.
        asr::MaterialDesc wood = rock;
        wood.color[0] = 0.45f, wood.color[1] = 0.3f, wood.color[2] = 0.18f;
        const uint32_t woodMaterial = mScene.addMaterial(wood);
        asr::MaterialDesc paint = rock;
        paint.color[0] = 0.7f, paint.color[1] = 0.05f, paint.color[2] = 0.04f;
        const uint32_t paintMaterial = mScene.addMaterial(paint);
        const auto beam = [this](uint32_t material, float x, float y, float low, float high, float sx, float sy)
        {
            for (uint32_t face = 0; face < 6; ++face)
            {
                place(mBoxFaces[face], material, x, y, (low + high) * 0.5f, sx, sy, high - low, false);
            }
        };
        for (float x = 254.f; x <= 278.f; x += 4.f)
        {
            for (float y : { 0.f, 3.f })
            {
                beam(x == 278.f ? paintMaterial : woodMaterial, x, y, bedHeight(x, y) - 0.5f, 2.5f, 0.3f, 0.3f);
            }
        }
        beam(woodMaterial, 266.f, 1.5f, 1.6f, 1.8f, 25.f, 3.4f);
        // Both lake cameras see the same strands crossing the waves at z = 0.
        asr::MaterialDesc hair;
        hair.texture = hairStrands(mTextures);
        place(mBoxFaces[0], mScene.addMaterial(hair), 293.f, -4.f, 0.f, 0.01f, 2.f, 4.f, false,
              asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_BLENDED);
    }

    void addPbrGrid(asr::LightSet& lights)
    {
        const float roughness[4] = { 0.02f, 0.2f, 0.6f, 1.f };
        const float metallic[3] = { 0.f, 0.5f, 1.f };
        const float gap = 1.3f;
        for (uint32_t block = 0; block < 2; ++block)
        {
            const float x0 = PBR_GRID[0] + float(block) * 12.f - 1.5f * gap;
            for (uint32_t row = 0; row < 4; ++row)
            {
                const float z = PBR_GRID[2] + (1.5f - float(row)) * gap;
                for (uint32_t column = 0; column < 4; ++column)
                {
                    asr::MaterialDesc material;
                    uint32_t flags = 0;
                    if (row < 3)
                    {
                        material.pbr = true;
                        material.linearColor = true;
                        material.metallic = metallic[row];
                        material.roughness = roughness[column];
                    }
                    else if (column < 2)
                    {
                        material.specular[0] = material.specular[1] = material.specular[2] = 1.f;
                        material.specular[3] = column == 0 ? 0.f : 0.8f; // matte, glossy
                    }
                    else
                    {
                        material.pbr = true;
                        material.linearColor = true;
                        material.roughness = 0.2f;
                        material.color[3] = column == 2 ? 1.f : 0.5f;
                        flags = column == 2 ? asr::INSTANCE_MASKED : asr::INSTANCE_BLENDED;
                    }
                    place(mSphere, mScene.addMaterial(material), x0 + float(column) * gap, PBR_GRID[1], z, 0.5f, 0.5f, 0.5f, false, flags);
                }
            }
        }
        const float x[3] = { 1.f, 0.f, 0.f }, y[3] = { 0.f, 0.f, 1.f }, z[3] = { 0.f, -1.f, 0.f }; // shines along -z: +y
        for (uint32_t block = 0; block < 2; ++block)
        {
            asr::LightDesc light;
            light.id = 2000 + block;
            light.position[0] = PBR_GRID[0] + float(block) * 12.f;
            light.position[1] = PBR_GRID[1] - 3.f;
            light.position[2] = PBR_GRID[2] + 0.5f;
            light.radius = 6.f;
            light.color[0] = light.color[1] = light.color[2] = 1.f;
            light.falloff = 0.f;
            if (block == 1)
            {
                light.flags = asr::LIGHT_PROJECTOR;
                std::memcpy(light.axisX, x, sizeof(x));
                std::memcpy(light.axisY, y, sizeof(y));
                std::memcpy(light.axisZ, z, sizeof(z));
                light.scale[0] = light.scale[1] = light.scale[2] = 0.5f;
                light.fov = 2.2f; // the whole block well inside the image's round fade
                light.focus = 0.f;
                light.ambiance = 0.5f;
            }
            lights.lights.push_back(light);
        }
        printf("pbr grid --camera %.1f %.1f %.1f %.1f %.1f %.1f\n", PBR_GRID[0] + 6.f, PBR_GRID[1] - 16.f, PBR_GRID[2], PBR_GRID[0] + 6.f, PBR_GRID[1],
               PBR_GRID[2]);
    }
    static constexpr float PBR_GRID[3] = { 20.f, 20.f, 300.f }; // the first block's centre

    static inline std::string sBladePath; // --blade OBJ DIR
    static inline std::string sBladeDir;

    // The body sways up to 3 mm sideways and 2 mm back and forth; the locks hang beside the
    // head, 8 to 11 cm out, over the shoulders, swaying a little more on their own.
    void updateCloseup(float seconds)
    {
        if (mCloseBodyInstance == 0)
        {
            return;
        }
        const float* f = mCloseFront;
        const float* s = mCloseSide;
        const float side = 0.003f * std::sin(0.8f * seconds);
        const float front = 0.002f * std::sin(1.3f * seconds + 0.5f);
        mScene.setInstance(mCloseBodyInstance, instanceDesc(mCloseBody, mCloseSkin, mCloseBase[0] + f[0] * front + s[0] * side,
                                                            mCloseBase[1] + f[1] * front + s[1] * side, mCloseBase[2], 1.f, 1.f, 1.f, 0));
        for (size_t i = 0; i < mCloseHairInstances.size(); ++i)
        {
            // The hair moves with the head.
            mScene.setInstance(mCloseHairInstances[i],
                               instanceDesc(mCloseHairMeshes[i], mCloseHairMaterial, mCloseBase[0] + mCloseHairOffset[0] + f[0] * front + s[0] * side,
                                            mCloseBase[1] + mCloseHairOffset[1] + f[1] * front + s[1] * side, mCloseBase[2] + mCloseHairOffset[2],
                                            mCloseHairScale, mCloseHairScale, mCloseHairScale, asr::INSTANCE_DOUBLE_SIDED | sCloseHairAlpha));
        }
        const auto at = [&](float alongFront, float alongSide, float up, float out[3])
        {
            for (int i = 0; i < 2; ++i)
            {
                out[i] = mCloseBase[i] + mCloseHead[i] + f[i] * (alongFront + front) + s[i] * (alongSide + side);
            }
            out[2] = mCloseBase[2] + mCloseHeight + up;
        };
        if (!mCloseLocksOn)
        {
            return;
        }
        float p[3];
        // A box is axis-aligned: the locks use the larger of the two flat axes for their width,
        // whichever way the sun faces.
        const bool frontIsX = std::abs(f[0]) >= std::abs(f[1]);
        for (uint32_t lock = 0; lock < CLOSE_LOCKS; ++lock)
        {
            const float sideOf = lock < CLOSE_LOCKS / 2 ? -1.f : 1.f;
            const float k = float(lock % (CLOSE_LOCKS / 2));
            const float sway = 0.0015f * std::sin(1.7f * seconds + float(lock));
            at(0.01f + 0.01f * k, sideOf * (0.08f + 0.01f * k) + sway, -0.08f - 0.02f * k, p);
            const float width = 0.05f, thick = 0.002f, length = 0.22f;
            for (uint32_t face = 0; face < 6; ++face)
            {
                // The lock's broad side faces front, so its strands shadow the chest.
                mScene.setInstance(mCloseLocks[lock][face], instanceDesc(mBoxFaces[face], mCloseHair, p[0], p[1], p[2] - length * 0.5f,
                                                                         frontIsX ? thick : width, frontIsX ? width : thick, length,
                                                                         asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_MASKED));
            }
        }
    }

    // Local shadow casters at the platform's centre (--contact-test, batch B): a sphere, a
    // wall slab and a moving sphere, to light with --projector from above.
    void addProjectorChecks()
    {
        const float top = 200.1f;
        place(mSphere, mMaterials[1], -0.8f, 0.f, top + 0.6f, 0.25f, 0.25f, 0.25f, false);
        place(mSphere, mMaterials[2], 0.6f, 0.f, top + 0.5f, 0.05f, 0.8f, 0.5f, false);
        const uint32_t instance = place(mSphere, mMaterials[3], 0.f, 0.9f, top + 0.4f, 0.15f, 0.15f, 0.15f, true);
        mMoving.push_back({ instance, mSphere, mMaterials[3], 0.f, 0.9f, top + 0.4f, 0.15f, 0.f });
    }

    // --sheet-test: a large two-sided opaque sheet above the city, for --camera close to it
    // with one of its corners behind the eye: --debug-view 1 must show one normal all over.
    void addSheetCheck()
    {
        place(mBoxFaces[4], mMaterials[1], 0.f, 0.f, 300.f, 60.f, 60.f, 1.f, false, asr::INSTANCE_DOUBLE_SIDED);
    }

    // --mirror-test, with --lake --water 0: a wall facing the sun and a moving ball before it,
    // both above the picture: the wall and the ball's shadow on it show in the water only.
    void addMirrorCheck(const float sun[3], float camera[6])
    {
        const float flatLength = std::max(std::sqrt(sun[0] * sun[0] + sun[1] * sun[1]), 1e-6f);
        const float f[2] = { sun[0] / flatLength, sun[1] / flatLength }; // towards the sun
        const float eye[3] = { 330.f, 0.f, 2.f };
        const float away = sMirrorDistance;
        // mBoxFaces[4]'s x across the wall, y up, its normal (z) towards the sun.
        const float x = eye[0] - f[0] * away, y = eye[1] - f[1] * away;
        const float rows[12] = { -f[1] * away * 2.f, 0.f, f[0] * 0.01f, x, f[0] * away * 2.f, 0.f, f[1] * 0.01f, y, 0.f, away * 2.f, 0.f, away };
        asr::MaterialDesc plain;
        plain.color[0] = plain.color[1] = plain.color[2] = 0.9f;
        asr::InstanceDesc wall = instanceDesc(mBoxFaces[4], mScene.addMaterial(plain), 0.f, 0.f, 0.f, 1.f, 1.f, 1.f, asr::INSTANCE_DOUBLE_SIDED);
        std::copy(rows, rows + 12, wall.objectToWorld);
        ++mInstances;
        mScene.addInstance(wall);
        // It circles 4 m around; its shadow falls about halfway up what the water mirrors.
        const float size = away * 0.08f;
        const float ball[3] = { x + f[0] * 6.f, y + f[1] * 6.f, away * 0.45f + 6.f * sun[2] / flatLength };
        const uint32_t instance = place(mSphere, mMaterials[3], ball[0], ball[1], ball[2], size, size, size, true);
        mMoving.push_back({ instance, mSphere, mMaterials[3], ball[0], ball[1], ball[2], size, 0.f });
        const float view[6] = { eye[0], eye[1], eye[2], eye[0] - f[0] * 2.f, eye[1] - f[1] * 2.f, 0.f };
        std::copy(view, view + 6, camera);
    }

    // --glass-test: sun, then an upright pane of blended glass, then what flickered behind it in
    // the viewer (glass flicker, 17 Dec 2026): a wall facing the sun 1.5 m behind the pane and
    // the platform's floor between them. The pane as the viewer's was: colour alpha 0.4 on an
    // opaque-alpha texture, not fullbright. `camera`: an eye behind the wall's side, looking
    // at the wall past the pane, for --camera and --camera-turn.
    void addGlassCheck(asr::TextureQueue& textures, const float sun[3], float camera[6])
    {
        const float top = 200.1f;
        const float flatLength = std::max(std::sqrt(sun[0] * sun[0] + sun[1] * sun[1]), 1e-6f);
        const float f[2] = { sun[0] / flatLength, sun[1] / flatLength }; // towards the sun
        const float s[2] = { -f[1], f[0] };
        const float base[2] = { s[0] * 14.f, s[1] * 14.f }; // clear of the other checks

        // An upright quad facing the sun: mBoxFaces[4]'s x along s, y up, its normal (z) along f.
        auto upright = [&](uint32_t material, float along, float width, float height, uint32_t flags)
        {
            const float depth = 0.002f;
            const float x = base[0] + f[0] * along, y = base[1] + f[1] * along;
            const float rows[12] = { s[0] * width, 0.f, f[0] * depth, x, s[1] * width, 0.f, f[1] * depth, y, 0.f, height, 0.f, top + height * 0.5f };
            asr::InstanceDesc desc = instanceDesc(mBoxFaces[4], material, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f, flags);
            std::copy(rows, rows + 12, desc.objectToWorld);
            ++mInstances;
            mScene.addInstance(desc);
        };

        asr::MaterialDesc glass;
        glass.texture = filled(textures, 64, [](uint32_t, uint32_t) { return 0xFFE8F0F4u; });
        glass.color[3] = sGlassAlpha;
        upright(mScene.addMaterial(glass), 0.f, 2.f, 2.f, asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_BLENDED);
        if (sGlassWallAlpha > 0.f) // a glass wall: the pane's shadow on a Mac OIT receiver
        {
            asr::MaterialDesc wall = glass;
            wall.color[3] = sGlassWallAlpha;
            upright(mScene.addMaterial(wall), -sGlassGap, 4.f, 3.f, asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_BLENDED);
        }
        else if (sGlassView > 0.f) // plain, so a pattern in its light shows
        {
            asr::MaterialDesc plain;
            plain.texture = glass.texture;
            upright(mScene.addMaterial(plain), -sGlassGap, 4.f, 3.f, 0u);
        }
        else
            upright(mMaterials[0], -sGlassGap, 4.f, 3.f, 0u); // the wall behind, lit through the pane

        // Down-sun of the pane, beside the wall's edge, looking along the wall at its lit part.
        // --glass-view M: instead, M in front of the wall's lit face, beside the pane.
        const float front = sGlassView > 0.f ? sGlassView - sGlassGap : 0.9f - sGlassGap;
        const float side = sGlassView > 0.f ? 0.4f * sGlassView : 2.6f;
        camera[0] = base[0] + f[0] * front + s[0] * side;
        camera[1] = base[1] + f[1] * front + s[1] * side;
        camera[2] = top + 1.2f;
        camera[3] = base[0] - f[0] * sGlassGap;
        camera[4] = base[1] - f[1] * sGlassGap;
        camera[5] = top + 1.f;
    }

    void addShadowChecks(asr::TextureQueue& textures, const float sun[3], float tubeSpot[3], float cardSpot[3], float canopySpot[3])
    {
        const float top = 200.1f;
        const float flatLength = std::max(std::sqrt(sun[0] * sun[0] + sun[1] * sun[1]), 1e-6f);
        const float f[2] = { sun[0] / flatLength, sun[1] / flatLength };
        const float s[2] = { -f[1], f[0] };
        tubeSpot[0] = s[0] * 6.f; tubeSpot[1] = s[1] * 6.f; tubeSpot[2] = top;
        cardSpot[0] = -s[0] * 6.f; cardSpot[1] = -s[1] * 6.f; cardSpot[2] = top;
        canopySpot[0] = -f[0] * 9.f; canopySpot[1] = -f[1] * 9.f; canopySpot[2] = top;

        std::vector<asr::SkinWeights> weights;
        const Mesh fine = makeTube(64, 24, weights);
        Mesh collapsed = fine;
        collapsed.indices.resize(24);
        const uint32_t single = mScene.addGeometry(build(fine, &CREATURE_BOX, weights.data()));
        const uint32_t collapsedId = mScene.addGeometry(build(collapsed, &CREATURE_BOX, weights.data()));
        const uint32_t withCollapsed = mScene.addGeometry(build(fine, &CREATURE_BOX, weights.data()), collapsedId, 30.f);
        const uint32_t tubes[3] = { single, withCollapsed, mTube };
        for (uint32_t i = 0; i < 3; ++i)
        {
            const float side = (float(i) - 1.f) * 1.2f;
            Creature creature;
            creature.material = mMaterials[1];
            creature.skeleton = mScene.addSkeleton(CREATURE_JOINTS);
            float rows[CREATURE_JOINTS * 12];
            creaturePose(0.f, tubeSpot[0] + f[0] * 6.f + s[0] * side, tubeSpot[1] + f[1] * 6.f + s[1] * side, 0.f, 0.f, rows);
            for (uint32_t joint = 0; joint < CREATURE_JOINTS; ++joint)
            {
                rows[joint * 12 + 11] += top;
            }
            mScene.poseSkeleton(creature.skeleton, rows, CREATURE_JOINTS, std::chrono::steady_clock::now());
            asr::InstanceDesc desc = tubeDesc(creature);
            desc.geometry = tubes[i];
            mScene.addInstance(desc);
        }

        asr::MaterialDesc white;
        white.texture = checker(textures, 0, 64, 0xFFFFFFFFu);
        white.color[3] = 0.5f;
        const uint32_t half = mScene.addMaterial(white);
        white.color[3] = 0.6f;
        white.alphaCutoff = 0.7f;
        const uint32_t hidden = mScene.addMaterial(white);
        white.alphaCutoff = 0.3f;
        const uint32_t solid = mScene.addMaterial(white);
        // Up-sun of the spot by the cards' height over the sun's tangent, so their shadows land on it.
        const float lift = 0.5f;
        const float back = lift * flatLength / std::max(sun[2], 1e-3f);
        const float cx = cardSpot[0] + f[0] * back, cy = cardSpot[1] + f[1] * back;
        place(mBoxFaces[4], half, cx, cy, top + lift, 2.f, 2.f, 1.f, false, asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_BLENDED);
        place(mBoxFaces[4], hidden, cx + s[0] * 1.8f, cy + s[1] * 1.8f, top + lift, 0.8f, 0.8f, 1.f, false, asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_MASKED);
        place(mBoxFaces[4], solid, cx - s[0] * 1.8f, cy - s[1] * 1.8f, top + lift, 0.8f, 0.8f, 1.f, false, asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_MASKED);
        // The cutoff on the texture's own alpha (review P1): uniform 0.6, colour alpha 1.
        asr::MaterialDesc textured;
        textured.texture = filled(textures, 16, [](uint32_t, uint32_t) { return 0x99FFFFFFu; });
        textured.alphaCutoff = 0.7f;
        const uint32_t texHidden = mScene.addMaterial(textured);
        textured.alphaCutoff = 0.3f;
        const uint32_t texSolid = mScene.addMaterial(textured);
        place(mBoxFaces[4], texHidden, cx + s[0] * 3.f, cy + s[1] * 3.f, top + lift, 0.8f, 0.8f, 1.f, false, asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_MASKED);
        place(mBoxFaces[4], texSolid, cx - s[0] * 3.f, cy - s[1] * 3.f, top + lift, 0.8f, 0.8f, 1.f, false, asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_MASKED);

        // The canopy: irregular leaf blobs from two crossed waves, 128 texels over 3 m.
        asr::MaterialDesc leaves;
        leaves.texture = filled(textures, 128, [](uint32_t x, uint32_t y)
        {
            const float v = std::sin(float(x) * 0.41f) * std::sin(float(y) * 0.37f) + std::sin(float(x + 2 * y) * 0.13f);
            return v > 0.35f ? 0xCC3A7A2Au : 0x00000000u;
        });
        const uint32_t leafMaterial = mScene.addMaterial(leaves);
        const float canopyLift = 8.f; // a tree's leaves over a face: about 7 texels of penumbra in cascade 0
        const float canopyBack = canopyLift * flatLength / std::max(sun[2], 1e-3f);
        place(mBoxFaces[4], leafMaterial, canopySpot[0] + f[0] * canopyBack, canopySpot[1] + f[1] * canopyBack, top + canopyLift, 3.f, 3.f, 1.f, false,
              asr::INSTANCE_DOUBLE_SIDED | asr::INSTANCE_BLENDED);
        // On the card's own edge, so the tiles it dirties hold part of the card in any sun.
        mShadowBox[0] = cx + s[0] * 0.85f;
        mShadowBox[1] = cy + s[1] * 0.85f;
        mShadowBox[2] = top + lift + 0.15f;
        mShadowBoxOn = false;
        mShadowBoxAt = -1.f;
    }

    void update(float seconds)
    {
        updateCloseup(seconds); // every frame, as an avatar's animation
        if (mShadowBox[2] != 0.f && seconds - mShadowBoxAt >= 0.5f)
        {
            mShadowBoxAt = seconds;
            mShadowBoxOn = !mShadowBoxOn;
            for (uint32_t face = 0; face < 6; ++face)
            {
                if (mShadowBoxOn)
                {
                    mShadowBoxFaces[face] = place(mBoxFaces[face], mMaterials[1], mShadowBox[0], mShadowBox[1], mShadowBox[2], 0.3f, 0.3f, 0.3f, false);
                }
                else
                {
                    mScene.removeInstance(mShadowBoxFaces[face]);
                }
            }
        }
        if (calm)
        {
            if (seconds - mLastMove >= 1.f / 45.f)
            {
                mLastMove = seconds;
                for (const Creature& creature : mCreatures)
                {
                    pose(creature, seconds); // the GPU carries each pose on to the frame's time
                }
            }
            if (mCreatures.size() < CREATURES && seconds - mLastArrival >= 0.1f)
            {
                mLastArrival = seconds;
                for (uint32_t i = 0; i < 4 && mCreatures.size() < CREATURES; ++i)
                {
                    arriveCreature(seconds);
                }
            }
            return;
        }
        if (seconds - mLastMove >= 1.f / 45.f)
        {
            mLastMove = seconds;
            for (const Moving& object : mMoving)
            {
                // --overlay: the first two are selected, a root and a linked child; the next
                // two are a highlighted root and the pie menu's object.
                static const uint32_t outlined[] = { asr::SELECTION_COLOR_ROOT, asr::SELECTION_COLOR_CHILD,
                                                     asr::SELECTION_COLOR_HIGHLIGHT_ROOT, asr::SELECTION_COLOR_TRANSIENT };
                const size_t index = size_t(&object - mMoving.data());
                const uint32_t flags = !mOverlays || index >= std::size(outlined) ? 0 : asr::instanceOutline(outlined[index]);
                asr::InstanceDesc desc = instanceDesc(object.geometry, object.material, object.x + 4.f * std::sin(seconds + object.phase),
                                                      object.y + 4.f * std::cos(seconds + object.phase), object.z, object.size, object.size, object.size, flags);
                mScene.setInstance(object.instance, desc);
            }
            mMoved += uint32_t(mMoving.size());
            for (const Creature& creature : mCreatures)
            {
                pose(creature, seconds);
            }
        }
        if (mCreatures.size() < CREATURES && seconds - mLastArrival >= 0.1f)
        {
            mLastArrival = seconds;
            for (uint32_t i = 0; i < 4 && mCreatures.size() < CREATURES; ++i)
            {
                arriveCreature(seconds);
            }
        }
        if (seconds - mLastCreatureChange >= 1.f)
        {
            // One creature goes and comes back, with a new skeleton; another changes its
            // material, which keeps its skinned geometry.
            mLastCreatureChange = seconds;
            const uint32_t count = uint32_t(mCreatures.size());
            Creature& gone = mCreatures[mCreatureChanges % count];
            removeCreature(gone);
            addCreature(gone, seconds);
            Creature& recoloured = mCreatures[(mCreatureChanges * 7 + 3) % count];
            recoloured.material = mMaterials[(mCreatureChanges * 5) % MATERIALS];
            mScene.setInstance(recoloured.tube, tubeDesc(recoloured));
            ++mCreatureChanges;
        }
        if (seconds - mLastSwap >= 0.5f)
        {
            mLastSwap = seconds;
            const uint32_t fresh = mScene.addGeometry(build(mKnotMesh));
            const uint32_t swapFlags = mOverlays ? asr::instanceOutline(asr::SELECTION_COLOR_ROOT) | asr::INSTANCE_FACE_SELECTED : 0;
            mScene.setInstance(mSwapInstance, instanceDesc(fresh, mMaterials[1], 0.f, 0.f, 30.f, 12.f, 12.f, 12.f, swapFlags));
            mScene.removeGeometry(mSwapGeometry);
            mSwapGeometry = fresh;
            ++mReplaced;
        }
    }

    uint32_t creatures() const { return uint32_t(mCreatures.size()); }
    uint32_t objects() const { return mObjects; }
    uint32_t instances() const { return mInstances; }
    uint32_t moved() const { return mMoved; }
    uint32_t replaced() const { return mReplaced; }
    uint32_t groundTexture() const { return mGroundTexture; } // a slot

private:
    static constexpr uint32_t OBJECTS = 16000;
    static constexpr uint32_t MATERIALS = 32;
    static constexpr float EXTENT = 128.f;

    struct Moving
    {
        uint32_t instance;
        uint32_t geometry;
        uint32_t material;
        float x, y, z, size, phase;
    };

    static constexpr uint32_t CREATURES = 160;
    static constexpr uint32_t FIRST_CREATURES = 8;

    struct Creature
    {
        uint32_t skeleton = 0;
        uint32_t tube = 0;
        uint32_t box[6]{};
        uint32_t material = 0;
        uint32_t morph = 0;
        bool morphed = false;
        bool blended = false;
        float x = 0.f, y = 0.f, phase = 0.f;
    };

    void pose(const Creature& creature, float seconds)
    {
        float rows[CREATURE_JOINTS * 12];
        const float wander = 0.3f * seconds + creature.phase;
        creaturePose(seconds, creature.x + 3.f * std::sin(wander), creature.y + 3.f * std::cos(wander), wander, creature.phase, rows);
        mScene.poseSkeleton(creature.skeleton, rows, CREATURE_JOINTS, std::chrono::steady_clock::now());
        if (creature.morph != 0)
        {
            const float weights[2] = { 0.5f + 0.5f * std::sin(1.5f * seconds + creature.phase), 1.f };
            mScene.setMorphWeights(creature.morph, weights, 2);
        }
    }

    asr::InstanceDesc tubeDesc(const Creature& creature) const
    {
        asr::InstanceDesc desc;
        desc.geometry = mTube;
        desc.material = creature.material;
        desc.skeleton = creature.skeleton;
        desc.skin = mSkin;
        desc.morph = creature.morph;
        desc.lodSize = CREATURE_HEIGHT;
        if (creature.blended)
        {
            desc.material = mAmber; // a see-through creature: skinned, through Mac OIT, seen from both sides as hair is
            desc.flags = asr::INSTANCE_BLENDED | asr::INSTANCE_DOUBLE_SIDED;
        }
        return desc;
    }

    void arriveCreature(float seconds)
    {
        const uint32_t i = uint32_t(mCreatures.size());
        const float angle = float(i) / CREATURES * TWO_PI;
        const float radius = (i % 2) == 0 ? 64.f : 76.f;
        mCreatures.push_back({});
        Creature& creature = mCreatures.back();
        creature.x = std::cos(angle) * radius;
        creature.y = std::sin(angle) * radius;
        creature.phase = float(i) * 0.7f;
        creature.material = mMaterials[i % MATERIALS];
        creature.morphed = (i % 2) == 1;
        creature.blended = (i % 4) == 2;
        addCreature(creature, seconds);
    }

    void addCreature(Creature& creature, float seconds)
    {
        creature.skeleton = mScene.addSkeleton(CREATURE_JOINTS);
        if (creature.morphed)
        {
            // The swell is masked in stripes, as a clothing alpha mask would leave it.
            creature.morph = mScene.addMorph(mMorphSet);
            std::vector<float> mask(mSwellSize);
            for (uint32_t i = 0; i < mSwellSize; ++i)
            {
                mask[i] = ((i / 3) % 2) == 0 ? 1.f : 0.f;
            }
            mScene.setMorphMask(creature.morph, 1, mask.data(), mSwellSize);
        }
        pose(creature, seconds);
        creature.tube = mScene.addInstance(tubeDesc(creature));
        for (uint32_t face = 0; face < 6; ++face)
        {
            // Half a metre wide, held 1.25 m above the top joint.
            asr::InstanceDesc desc = instanceDesc(mBoxFaces[face], creature.material, 0.f, 0.f, 1.25f, 0.5f, 0.5f, 0.5f);
            desc.skeleton = creature.skeleton;
            desc.joint = CREATURE_JOINTS - 1;
            desc.lodCenter[2] = 1.25f;
            desc.lodSize = 0.5f;
            if (creature.blended)
            {
                desc.material = mAmber; // a see-through attachment
                desc.flags = asr::INSTANCE_BLENDED;
            }
            creature.box[face] = mScene.addInstance(desc);
        }
        mInstances += 7;
    }

    void removeCreature(Creature& creature)
    {
        mScene.removeInstance(creature.tube);
        for (uint32_t box : creature.box)
        {
            mScene.removeInstance(box);
        }
        mScene.removeSkeleton(creature.skeleton);
        mScene.removeMorph(creature.morph);
        creature.morph = 0;
        mInstances -= 7;
    }

    // One texture is large enough to span several frames of uploads.
    static uint32_t checker(asr::TextureQueue& textures, uint32_t index, uint32_t SIZE, uint32_t dark)
    {
        asr::TextureDesc desc;
        desc.width = SIZE;
        desc.height = SIZE;
        desc.mipLevels = 1;
        while ((SIZE >> desc.mipLevels) != 0)
        {
            ++desc.mipLevels;
        }
        const uint32_t cell = 8u << (index % 4);
        std::vector<uint32_t> pixels(SIZE * SIZE);
        for (uint32_t y = 0; y < SIZE; ++y)
        {
            for (uint32_t x = 0; x < SIZE; ++x)
            {
                pixels[y * SIZE + x] = ((x / cell + y / cell) & 1) ? 0xFFFFFFFFu : dark;
            }
        }
        const uint32_t slot = textures.create(desc);
        textures.upload(slot, 0, 0, 0, SIZE, SIZE, pixels.data(), pixels.size() * sizeof(uint32_t));
        textures.generateMips(slot);
        return slot;
    }

    // A SIZE by SIZE texture of `pixel(x, y)` (RGBA, alpha in the top byte), with mips.
    template <typename Pixel> static uint32_t filled(asr::TextureQueue& textures, uint32_t SIZE, Pixel pixel)
    {
        asr::TextureDesc desc;
        desc.width = SIZE;
        desc.height = SIZE;
        desc.mipLevels = 1;
        while ((SIZE >> desc.mipLevels) != 0)
        {
            ++desc.mipLevels;
        }
        std::vector<uint32_t> pixels(SIZE * SIZE);
        for (uint32_t y = 0; y < SIZE; ++y)
        {
            for (uint32_t x = 0; x < SIZE; ++x)
            {
                pixels[y * SIZE + x] = pixel(x, y);
            }
        }
        const uint32_t slot = textures.create(desc);
        textures.upload(slot, 0, 0, 0, SIZE, SIZE, pixels.data(), pixels.size() * sizeof(uint32_t));
        textures.generateMips(slot);
        return slot;
    }

    static float hillHeight(float x, float y)
    {
        return 12.f + 10.f * std::sin(x * 0.021f) * std::cos(y * 0.017f) + 4.f * std::sin(x * 0.11f + y * 0.07f);
    }

    // A region of ground east of the city, as the viewer's terrain arrives: 4 by 4 patches,
    // each with four LODs that share their edges, packed in one box for the whole region.
    // The west half blends four textures, the east half four materials in three planes.
    void addHills(asr::SceneQueue& scene, asr::TextureQueue& textures)
    {
        constexpr uint32_t PATCHES = 4;
        constexpr uint32_t SIZE = 16;
        constexpr float SPACING = 4.f;
        constexpr float WIDTH = PATCHES * SIZE * SPACING;
        const float origin[3] = { EXTENT * 1.15f, -WIDTH * 0.5f, 0.f };

        asr::TerrainDesc classic;
        asr::TerrainDesc materials;
        materials.kind = asr::TERRAIN_MATERIALS;
        materials.planes = 3;
        for (uint32_t i = 0; i < asr::TERRAIN_LAYERS; ++i)
        {
            const uint32_t bits = asr::uiTextureBits(checker(textures, i + 1, 128, 0xFF000000u | (0x3F << (i * 6 % 24))), asr::UISampler::LinearWrap);
            classic.layers[i].texture = bits;
            classic.layers[i].uvRow0[0] = 1.f / 12.f; // RenderTerrainScale
            classic.layers[i].uvRow1[1] = 1.f / 12.f;
            materials.layers[i].texture = bits;
            materials.layers[i].uvRow0[0] = 1.f / 8.f; // RenderTerrainPBRScale, with no texture transform
            materials.layers[i].uvRow1[1] = 1.f / 8.f;
            materials.layers[i].color[i % 3] = 0.6f;
        }
        classic.ramp = materials.ramp = asr::uiTextureBits(ramp(textures), asr::UISampler::LinearClamp);
        const uint32_t terrains[2] = { scene.addTerrain(classic), scene.addTerrain(materials) };

        const asr::GeometryBox box{ { WIDTH * 0.5f, WIDTH * 0.5f, 20.f }, WIDTH * 0.5f };
        uint32_t terrainMaterials[2];
        for (uint32_t i = 0; i < 2; ++i)
        {
            asr::MaterialDesc material;
            material.terrain = terrains[i];
            for (uint32_t axis = 0; axis < 3; ++axis)
            {
                material.planarScale[axis] = box.scale;
                material.planarOffset[axis] = box.center[axis];
            }
            terrainMaterials[i] = scene.addMaterial(material);
        }

        constexpr uint32_t POINTS = SIZE + 1;
        std::vector<float> heights(POINTS * POINTS);
        std::vector<float> normals(POINTS * POINTS * 3);
        std::vector<float> blends(POINTS * POINTS * 2);
        std::vector<asr::SceneVertex> vertices;
        std::vector<uint16_t> indices;
        for (uint32_t py = 0; py < PATCHES; ++py)
        {
            for (uint32_t px = 0; px < PATCHES; ++px)
            {
                asr::TerrainGrid grid;
                grid.size = SIZE;
                grid.origin[0] = px * SIZE * SPACING;
                grid.origin[1] = py * SIZE * SPACING;
                grid.spacing = SPACING;
                for (uint32_t y = 0; y < POINTS; ++y)
                {
                    for (uint32_t x = 0; x < POINTS; ++x)
                    {
                        const uint32_t at = y * POINTS + x;
                        const float rx = grid.origin[0] + x * SPACING;
                        const float ry = grid.origin[1] + y * SPACING;
                        heights[at] = hillHeight(rx, ry);
                        float n[3] = { hillHeight(rx - 1.f, ry) - hillHeight(rx + 1.f, ry), hillHeight(rx, ry - 1.f) - hillHeight(rx, ry + 1.f), 2.f };
                        const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                        for (uint32_t axis = 0; axis < 3; ++axis)
                        {
                            normals[at * 3 + axis] = n[axis] / length;
                        }
                        blends[at * 2] = std::min(std::max((heights[at] - 2.f) / 24.f * 3.f + 0.4f * std::sin(rx * 0.3f), 0.f), 3.f);
                        blends[at * 2 + 1] = 0.5f + 0.5f * std::sin(rx * 0.13f + ry * 0.29f);
                    }
                }
                grid.heights = heights.data();
                grid.normals = normals.data();
                grid.blends = blends.data();

                uint32_t coarser = 0;
                const float coarserAt[4] = { 0.f, 2.f / 0.15f, 4.f / 0.15f, 8.f / 0.15f }; // as the viewer's, which terrainMorphed() assumes
                for (int lod = 3; lod >= 0; --lod)
                {
                    asr::buildTerrainLod(grid, 1u << lod, vertices, indices);
                    coarser = scene.addGeometry(asr::buildGeometry(vertices.data(), uint32_t(vertices.size()), indices.data(), uint32_t(indices.size()), &box), coarser,
                                                coarserAt[lod + 1 < 4 ? lod + 1 : 3]);
                }

                asr::InstanceDesc desc = instanceDesc(coarser, terrainMaterials[px < PATCHES / 2 ? 0 : 1], origin[0], origin[1], origin[2], 1.f, 1.f, 1.f);
                const float half = SIZE * SPACING * 0.5f;
                desc.lodCenter[0] = origin[0] + grid.origin[0] + half;
                desc.lodCenter[1] = origin[1] + grid.origin[1] + half;
                desc.lodCenter[2] = hillHeight(grid.origin[0] + half, grid.origin[1] + half);
                desc.lodSize = half * 1.4142f;
                ++mInstances;
                scene.addInstance(desc);
            }
        }
    }

    // Like the viewer's alpha ramp: full at 0, gone at 1, along u.
    // A tangent-space normal map of domed tiles, made once: 8 by 8 domes over 256 pixels.
    uint32_t normalTiles(asr::TextureQueue& textures)
    {
        if (mNormalTiles != 0)
        {
            return mNormalTiles;
        }
        constexpr uint32_t SIZE = 256;
        constexpr float CELL = 32.f;
        asr::TextureDesc desc;
        desc.width = SIZE;
        desc.height = SIZE;
        desc.mipLevels = 9;
        std::vector<uint32_t> pixels(SIZE * SIZE);
        for (uint32_t y = 0; y < SIZE; ++y)
        {
            for (uint32_t x = 0; x < SIZE; ++x)
            {
                const float u = std::fmod(float(x) + 0.5f, CELL) / CELL * 2.f - 1.f;
                const float v = std::fmod(float(y) + 0.5f, CELL) / CELL * 2.f - 1.f;
                const float r2 = u * u + v * v;
                float nx = 0.f;
                float ny = 0.f;
                if (r2 < 0.8f)
                {
                    nx = u * 0.8f;
                    ny = v * 0.8f;
                }
                const float nz = std::sqrt(std::max(1.f - nx * nx - ny * ny, 0.f));
                const auto byte = [](float c) { return uint32_t(std::lround((c * 0.5f + 0.5f) * 255.f)); };
                pixels[y * SIZE + x] = 0xFF000000u | (byte(nz) << 16) | (byte(ny) << 8) | byte(nx);
            }
        }
        mNormalTiles = textures.create(desc);
        textures.upload(mNormalTiles, 0, 0, 0, SIZE, SIZE, pixels.data(), pixels.size() * sizeof(uint32_t));
        textures.generateMips(mNormalTiles);
        return mNormalTiles;
    }

    static uint32_t ramp(asr::TextureQueue& textures)
    {
        constexpr uint32_t WIDTH = 64;
        constexpr uint32_t HEIGHT = 4;
        asr::TextureDesc desc;
        desc.width = WIDTH;
        desc.height = HEIGHT;
        desc.mipLevels = 1;
        std::vector<uint32_t> pixels(WIDTH * HEIGHT);
        for (uint32_t y = 0; y < HEIGHT; ++y)
        {
            for (uint32_t x = 0; x < WIDTH; ++x)
            {
                const uint32_t alpha = 255u - x * 255u / (WIDTH - 1);
                pixels[y * WIDTH + x] = (alpha << 24) | 0x00FFFFFFu;
            }
        }
        const uint32_t slot = textures.create(desc);
        textures.upload(slot, 0, 0, 0, WIDTH, HEIGHT, pixels.data(), pixels.size() * sizeof(uint32_t));
        return slot;
    }

    static asr::InstanceDesc instanceDesc(uint32_t geometry, uint32_t material, float x, float y, float z, float sx, float sy, float sz, uint32_t flags = 0)
    {
        asr::InstanceDesc desc;
        desc.geometry = geometry;
        desc.material = material;
        desc.flags = flags;
        const float rows[12] = { sx, 0.f, 0.f, x, 0.f, sy, 0.f, y, 0.f, 0.f, sz, z };
        std::copy(rows, rows + 12, desc.objectToWorld);
        return desc;
    }

    uint32_t place(uint32_t geometry, uint32_t material, float x, float y, float z, float sx, float sy, float sz, bool, uint32_t flags = 0)
    {
        ++mInstances;
        return mScene.addInstance(instanceDesc(geometry, material, x, y, z, sx, sy, sz, flags));
    }

    asr::SceneQueue& mScene;
    bool mStreet;
    bool mContactTest;
    uint32_t mFence = 0;
    uint32_t mHair = 0; // --contact-test's sheet: mFence's holes, sub-millimetre
    uint32_t mGroundTexture = 0;
    uint32_t mNormalTiles = 0; // normalTiles()
    uint32_t mBoxFaces[6]{};
    uint32_t mSphere = 0;
    uint32_t mKnot = 0;
    Mesh mKnotMesh;
    uint32_t mMaterials[MATERIALS]{};
    std::vector<Moving> mMoving;
    uint32_t mSwapGeometry = 0;
    uint32_t mSwapInstance = 0;
    bool mOverlays = false; // see showOverlays()
    uint32_t mObjects = 0;
    uint32_t mInstances = 0;
    uint32_t mMoved = 0;
    uint32_t mReplaced = 0;
    float mLastMove = 0.f;
    float mShadowBox[3]{};         // addShadowChecks(): the box that comes and goes, z 0 without it
    uint32_t mShadowBoxFaces[6]{};
    bool mShadowBoxOn = false;
    float mShadowBoxAt = 0.f;
    static constexpr uint32_t CLOSE_LOCKS = 8; // addCloseup(): 4 hair locks each side of the face
    float mCloseBase[3]{};
    float mCloseFront[2]{};
    float mCloseSide[2]{};
    float mCloseHeight = 0.f; // the body's top
    float mCloseHead[2]{};    // its head's centre across, from its base
    bool mCloseLocksOn = false; // hair locks for a bald body
    uint32_t mCloseBody = 0;  // its geometry
    uint32_t mCloseBodyInstance = 0;
    uint32_t mCloseSkin = 0;
    uint32_t mCloseLocks[CLOSE_LOCKS][6]{};
    uint32_t mCloseHair = 0;
    std::vector<uint32_t> mCloseHairMeshes; // --closeup-hair: its geometries (16-bit pieces), material and instances
    uint32_t mCloseHairMaterial = 0;
    std::vector<uint32_t> mCloseHairInstances;
    float mCloseHairScale = 1.f; // addCloseup(): the hair fitted to the head
public:
    static inline uint32_t sCloseHairAlpha = asr::INSTANCE_MASKED; // --closeup-hair-blended: INSTANCE_BLENDED, as alpha-blend SL hair (audit S5)
private:
    float mCloseHairOffset[3]{};     // from the body's base, to sit on its head
    float mLastSwap = 0.f;
    uint32_t mTube = 0;
    uint32_t mSkin = 0;
    uint32_t mMorphSet = 0;
    uint32_t mSwellSize = 0;
    uint32_t mAmber = 0;
    std::vector<Creature> mCreatures;
    uint32_t mCreatureChanges = 0;
    float mLastCreatureChange = 0.f;
    float mLastArrival = 0.f;
};

} // namespace asrtest

#endif // ASR_HAS_DEVICE
