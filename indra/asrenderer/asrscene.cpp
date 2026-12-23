/**
 * @file asrscene.cpp
 * asrscene.cpp
 * See asrscene.h.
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
#include "asrscene.h"
#include "asrclusterreuse.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <utility>

namespace asr
{

// A cluster's own vertex list holds at most this many: CLUSTER_MAX_VERTICES in the shaders.
constexpr uint32_t CLUSTER_MAX_VERTICES = 64;

// Vertex reuse inside clusters, counted over every geometry built: how many triangle corners
// each listed vertex serves. Read by clusterReuse() (asrclusterreuse.h).
static std::atomic<uint64_t> sReuseCorners{ 0 }, sReuseVertices{ 0 }, sReuseClusters{ 0 };
static std::atomic<uint32_t> sReuseMostVertices{ 0 };

ClusterReuse clusterReuse()
{
    return { sReuseCorners.load(), sReuseVertices.load(), sReuseClusters.load(), sReuseMostVertices.load() };
}

namespace
{

struct Vec3
{
    float x, y, z;
};

Vec3 operator-(const Vec3& a, const Vec3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
Vec3 operator+(const Vec3& a, const Vec3& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
Vec3 operator*(const Vec3& a, float b) { return { a.x * b, a.y * b, a.z * b }; }
float dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(const Vec3& a, const Vec3& b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
float length(const Vec3& a) { return std::sqrt(dot(a, a)); }

Vec3 normalized(const Vec3& a)
{
    const float size = length(a);
    return size > 0.f ? a * (1.f / size) : Vec3{ 0.f, 0.f, 1.f };
}

Vec3 positionOf(const SceneVertex& vertex)
{
    return { vertex.position[0], vertex.position[1], vertex.position[2] };
}

int16_t snorm16(float value)
{
    return int16_t(std::lround(std::clamp(value, -1.f, 1.f) * 32767.f));
}

void octahedral(const float* n, int16_t out[2])
{
    const float sum = std::fabs(n[0]) + std::fabs(n[1]) + std::fabs(n[2]);
    float x = sum > 0.f ? n[0] / sum : 0.f;
    float y = sum > 0.f ? n[1] / sum : 0.f;
    if (n[2] < 0.f)
    {
        const float wrappedX = (1.f - std::fabs(y)) * (x >= 0.f ? 1.f : -1.f);
        y = (1.f - std::fabs(x)) * (y >= 0.f ? 1.f : -1.f);
        x = wrappedX;
    }
    out[0] = snorm16(x);
    out[1] = snorm16(y);
}

uint32_t coneBits(const Vec3& axis, float cutoff)
{
    // Rounded so the packed cone never claims more than the real one.
    const auto byteOf = [](float value) { return uint32_t(uint8_t(int8_t(std::clamp(std::lround(value * 127.f), -127l, 127l)))); };
    // One step per axis of rounding error in the packed axis, plus the cutoff's own.
    const float packedCutoff = std::min(1.f, cutoff + 4.f / 127.f);
    return byteOf(axis.x) | byteOf(axis.y) << 8 | byteOf(axis.z) << 16 | byteOf(packedCutoff) << 24;
}

// The narrowest cone around the average of these unit normals that holds them all.
uint32_t normalCone(const std::vector<Vec3>& normals)
{
    Vec3 sum{ 0.f, 0.f, 0.f };
    for (const Vec3& normal : normals)
    {
        sum = sum + normal;
    }
    const Vec3 axis = normalized(sum);
    float cutoff = 1.f;
    for (const Vec3& normal : normals)
    {
        cutoff = std::min(cutoff, dot(normal, axis));
    }
    // Cutoff here is the sine of how far normals stray past the plane: 1 turns the test off.
    const float sine = cutoff <= 0.f || normals.empty() ? 1.f : std::sqrt(std::max(1.f - cutoff * cutoff, 0.f));
    return coneBits(axis, sine);
}

// Spreads the low 10 bits of value so two zero bits follow each one.
uint32_t spreadBits(uint32_t value)
{
    value &= 0x3FFu;
    value = (value | (value << 16)) & 0x030000FFu;
    value = (value | (value << 8)) & 0x0300F00Fu;
    value = (value | (value << 4)) & 0x030C30C3u;
    value = (value | (value << 2)) & 0x09249249u;
    return value;
}

// Where a packed position falls on a curve that visits nearby places one after another.
uint32_t mortonCode(const float center[3])
{
    const auto cell = [](float value) { return uint32_t(std::clamp((value + 1.f) * 512.f, 0.f, 1023.f)); };
    return spreadBits(cell(center[0])) | spreadBits(cell(center[1])) << 1 | spreadBits(cell(center[2])) << 2;
}

// Triangles grow out from a seed through shared vertices, nearest first, and turning
// away from the cluster's facing costs extra. So a cluster is compact and tends to face
// one way, which is what lets the GPU reject it whole.
class Clusterizer
{
public:
    Clusterizer(const SceneVertex* vertices, uint32_t vertexCount, const uint16_t* indices, uint32_t triangleCount)
        : mVertices(vertices), mIndices(indices), mTriangleCount(triangleCount)
    {
        mFirst.assign(size_t(vertexCount) + 1, 0);
        mVertexStamp.assign(vertexCount, 0);
        for (uint32_t i = 0; i < triangleCount * 3; ++i)
        {
            ++mFirst[size_t(indices[i]) + 1];
        }
        for (uint32_t i = 0; i < vertexCount; ++i)
        {
            mFirst[size_t(i) + 1] += mFirst[i];
        }
        mTriangles.resize(size_t(triangleCount) * 3);
        std::vector<uint32_t> next(mFirst.begin(), mFirst.end() - 1);
        for (uint32_t triangle = 0; triangle < triangleCount; ++triangle)
        {
            for (uint32_t corner = 0; corner < 3; ++corner)
            {
                mTriangles[next[indices[triangle * 3 + corner]]++] = triangle;
            }
        }
        mUsed.assign(triangleCount, 0);
        mQueued.assign(triangleCount, 0);
    }

    // The next cluster's triangles. False when none remain.
    bool next(std::vector<uint32_t>& cluster)
    {
        cluster.clear();
        while (mSeed < mTriangleCount && mUsed[mSeed])
        {
            ++mSeed;
        }
        if (mSeed == mTriangleCount)
        {
            return false;
        }

        ++mStamp;
        mFrontier.clear();
        Vec3 center{ 0.f, 0.f, 0.f };
        Vec3 facing{ 0.f, 0.f, 0.f };
        uint32_t chosen = mSeed;
        mVertexCount = 0;
        while (true)
        {
            mUsed[chosen] = 1;
            cluster.push_back(chosen);
            mVertexCount += newVertices(chosen);
            for (uint32_t corner = 0; corner < 3; ++corner)
            {
                mVertexStamp[mIndices[chosen * 3 + corner]] = mStamp;
            }
            const Vec3 centre = centroid(chosen);
            center = center + (centre - center) * (1.f / float(cluster.size()));
            facing = facing + normal(chosen);
            for (uint32_t corner = 0; corner < 3; ++corner)
            {
                const uint32_t vertex = mIndices[chosen * 3 + corner];
                for (uint32_t i = mFirst[vertex]; i < mFirst[size_t(vertex) + 1]; ++i)
                {
                    const uint32_t neighbour = mTriangles[i];
                    if (!mUsed[neighbour] && mQueued[neighbour] != mStamp)
                    {
                        mQueued[neighbour] = mStamp;
                        mFrontier.push_back(neighbour);
                    }
                }
            }
            if (cluster.size() == CLUSTER_MAX_TRIANGLES)
            {
                return true;
            }

            float best = std::numeric_limits<float>::max();
            size_t bestAt = mFrontier.size();
            const Vec3 facingAxis = normalized(facing);
            for (size_t i = 0; i < mFrontier.size(); ++i)
            {
                const uint32_t candidate = mFrontier[i];
                if (mVertexCount + newVertices(candidate) > CLUSTER_MAX_VERTICES)
                {
                    continue; // a mesh-shader workgroup holds at most this many vertices
                }
                const Vec3 offset = centroid(candidate) - center;
                const float turn = 1.5f - dot(normal(candidate), facingAxis);
                const float score = dot(offset, offset) * turn;
                if (score < best)
                {
                    best = score;
                    bestAt = i;
                }
            }
            if (bestAt == mFrontier.size())
            {
                return true; // this piece of the surface is used up
            }
            chosen = mFrontier[bestAt];
            mFrontier[bestAt] = mFrontier.back();
            mFrontier.pop_back();
        }
    }

private:
    // Corners of a triangle the growing cluster does not hold yet, each vertex counted once.
    uint32_t newVertices(uint32_t triangle) const
    {
        const uint16_t* v = mIndices + triangle * 3;
        uint32_t count = 0;
        for (uint32_t i = 0; i < 3; ++i)
        {
            const bool repeat = (i > 0 && v[i] == v[0]) || (i > 1 && v[i] == v[1]);
            count += !repeat && mVertexStamp[v[i]] != mStamp ? 1u : 0u;
        }
        return count;
    }

    Vec3 corner(uint32_t triangle, uint32_t index) const
    {
        return positionOf(mVertices[mIndices[triangle * 3 + index]]);
    }

    Vec3 centroid(uint32_t triangle) const
    {
        return (corner(triangle, 0) + corner(triangle, 1) + corner(triangle, 2)) * (1.f / 3.f);
    }

    Vec3 normal(uint32_t triangle) const
    {
        const Vec3 a = corner(triangle, 0);
        return normalized(cross(corner(triangle, 1) - a, corner(triangle, 2) - a));
    }

    const SceneVertex* mVertices;
    const uint16_t* mIndices;
    uint32_t mTriangleCount;
    std::vector<uint32_t> mFirst;     // where each vertex's triangles start in mTriangles
    std::vector<uint32_t> mTriangles;
    std::vector<uint8_t> mUsed;
    std::vector<uint32_t> mQueued;    // the stamp of the cluster that queued it
    std::vector<uint32_t> mFrontier;
    std::vector<uint32_t> mVertexStamp; // the stamp of the cluster that holds it
    uint32_t mVertexCount = 0;          // in the cluster being grown
    uint32_t mSeed = 0;
    uint32_t mStamp = 0;
};

// A cluster of the Clusterizer's, as mergePieces() weighs it. Sphere in packed space.
struct ClusterPiece
{
    std::vector<uint32_t> triangles;
    std::vector<uint16_t> vertices; // sorted, each once
    Vec3 center;
    float radius;
    Vec3 facing;   // the sum of its unit normals
    uint32_t code; // mortonCode() of the centre
};

// The Clusterizer stops where a connected surface ends, and SL's meshes are cut in small ones
// by UV seams, hard edges and hair cards: a crowd's clusters held 18 triangles of 64, and every
// cluster costs its cull, its bounds and a mesh-shader workgroup however full (22 December
// 2026). So pieces near each other share a cluster: no wider than `reach`, or than the wider of
// the two already is, and facing about the same way, or both no way, so that culling still drops
// what it dropped.
void mergePieces(std::vector<ClusterPiece>& pieces, float reach)
{
    constexpr uint32_t WINDOW = 32;      // unmerged pieces looked at along the curve
    constexpr float FACING_TOGETHER = 0.5f; // the cosine between two pieces' facings
    static constexpr float FACES_ONE_WAY = 0.5f;   // the mean normal's length from which a piece has a facing
    std::stable_sort(pieces.begin(), pieces.end(), [](const ClusterPiece& a, const ClusterPiece& b) { return a.code < b.code; });
    const auto facesOneWay = [](const ClusterPiece& piece) { return length(piece.facing) > FACES_ONE_WAY * float(piece.triangles.size()); };
    std::vector<uint16_t> together;
    for (size_t i = 0; i < pieces.size(); ++i)
    {
        ClusterPiece& piece = pieces[i];
        while (!piece.triangles.empty() && piece.triangles.size() < CLUSTER_MAX_TRIANGLES)
        {
            const bool oneWay = facesOneWay(piece);
            const Vec3 axis = normalized(piece.facing);
            float best = std::numeric_limits<float>::max();
            size_t bestAt = 0;
            uint32_t seen = 0;
            for (size_t j = i + 1; j < pieces.size() && seen < WINDOW; ++j)
            {
                const ClusterPiece& other = pieces[j];
                if (other.triangles.empty())
                {
                    continue; // merged already
                }
                ++seen;
                if (piece.triangles.size() + other.triangles.size() > CLUSTER_MAX_TRIANGLES || oneWay != facesOneWay(other) ||
                    (oneWay && dot(axis, normalized(other.facing)) < FACING_TOGETHER))
                {
                    continue;
                }
                const float widest = std::max(piece.radius, other.radius);
                const float radius = std::max(widest, (length(other.center - piece.center) + piece.radius + other.radius) * 0.5f);
                if (radius >= best || radius > std::max(reach, widest))
                {
                    continue;
                }
                together.clear();
                std::set_union(piece.vertices.begin(), piece.vertices.end(), other.vertices.begin(), other.vertices.end(), std::back_inserter(together));
                if (together.size() <= CLUSTER_MAX_VERTICES)
                {
                    best = radius;
                    bestAt = j;
                }
            }
            if (bestAt == 0)
            {
                break;
            }
            ClusterPiece& other = pieces[bestAt];
            together.clear();
            std::set_union(piece.vertices.begin(), piece.vertices.end(), other.vertices.begin(), other.vertices.end(), std::back_inserter(together));
            piece.vertices = together;
            piece.triangles.insert(piece.triangles.end(), other.triangles.begin(), other.triangles.end());
            piece.facing = piece.facing + other.facing;
            // The sphere around both spheres.
            const Vec3 apart = other.center - piece.center;
            const float distance = length(apart);
            if (distance + other.radius > piece.radius)
            {
                piece.center = distance + piece.radius <= other.radius ? other.center : piece.center + apart * ((best - piece.radius) / distance);
                piece.radius = best;
            }
            other = ClusterPiece();
        }
    }
    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [](const ClusterPiece& piece) { return piece.triangles.empty(); }), pieces.end());
}

template <class T>
void appendBytes(std::vector<uint8_t>& blob, const std::vector<T>& values)
{
    const size_t start = blob.size();
    blob.resize(start + values.size() * sizeof(T));
    memcpy(blob.data() + start, values.data(), values.size() * sizeof(T));
}

} // namespace

GeometryData buildGeometry(const SceneVertex* vertices, uint32_t vertexCount, const uint16_t* indices, uint32_t indexCount, const GeometryBox* box,
                           const SkinWeights* weights)
{
    GeometryData geometry;
    const uint32_t triangleCount = indexCount / 3;
    if (vertexCount == 0 || triangleCount == 0)
    {
        return geometry;
    }

    // One scale for all three axes, because cluster bounds and normal cones must stay
    // true in packed space. A flat face just leaves most of one axis unused.
    Vec3 low = positionOf(vertices[0]);
    Vec3 high = low;
    for (uint32_t i = 1; i < vertexCount; ++i)
    {
        const Vec3 p = positionOf(vertices[i]);
        low = { std::min(low.x, p.x), std::min(low.y, p.y), std::min(low.z, p.z) };
        high = { std::max(high.x, p.x), std::max(high.y, p.y), std::max(high.z, p.z) };
    }
    const Vec3 extent = (high - low) * 0.5f;
    const Vec3 center = box ? Vec3{ box->center[0], box->center[1], box->center[2] } : (low + high) * 0.5f;
    const float scale = box ? box->scale : std::max({ extent.x, extent.y, extent.z, 1e-6f });
    geometry.center[0] = center.x;
    geometry.center[1] = center.y;
    geometry.center[2] = center.z;
    geometry.scale = scale;
    // The mean triangle's width, as an equilateral triangle of the mean area: what a shadow
    // texel must reach to show this LOD's detail (shadow LOD, asrSceneSkinC.glsl).
    double area = 0.0;
    for (uint32_t t = 0; t < triangleCount; ++t)
    {
        const Vec3 a = positionOf(vertices[indices[t * 3]]);
        const Vec3 e1 = positionOf(vertices[indices[t * 3 + 1]]) - a;
        const Vec3 e2 = positionOf(vertices[indices[t * 3 + 2]]) - a;
        const Vec3 c{ e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x };
        area += 0.5 * std::sqrt(double(c.x) * c.x + double(c.y) * c.y + double(c.z) * c.z);
    }
    geometry.triangleWidth = float(std::sqrt(4.0 * area / (std::sqrt(3.0) * triangleCount)));
    const auto packed = [&](uint32_t vertex) { return (positionOf(vertices[vertex]) - center) * (1.f / scale); };

    std::vector<uint16_t> ordered;
    ordered.reserve(size_t(indexCount) + triangleCount / CLUSTER_MAX_TRIANGLES + 1);
    Clusterizer clusterizer(vertices, vertexCount, indices, triangleCount);
    std::vector<uint32_t> grown;
    std::vector<ClusterPiece> pieces;
    while (clusterizer.next(grown))
    {
        ClusterPiece piece{};
        piece.triangles = grown;
        Vec3 pieceLow{ 2.f, 2.f, 2.f };
        Vec3 pieceHigh{ -2.f, -2.f, -2.f };
        for (uint32_t triangle : grown)
        {
            Vec3 p[3];
            for (uint32_t corner = 0; corner < 3; ++corner)
            {
                const uint16_t vertex = indices[triangle * 3 + corner];
                piece.vertices.push_back(vertex);
                p[corner] = packed(vertex);
                pieceLow = { std::min(pieceLow.x, p[corner].x), std::min(pieceLow.y, p[corner].y), std::min(pieceLow.z, p[corner].z) };
                pieceHigh = { std::max(pieceHigh.x, p[corner].x), std::max(pieceHigh.y, p[corner].y), std::max(pieceHigh.z, p[corner].z) };
            }
            const Vec3 facing = cross(p[1] - p[0], p[2] - p[0]);
            if (dot(facing, facing) > 0.f)
            {
                piece.facing = piece.facing + normalized(facing);
            }
        }
        std::sort(piece.vertices.begin(), piece.vertices.end());
        piece.vertices.erase(std::unique(piece.vertices.begin(), piece.vertices.end()), piece.vertices.end());
        piece.center = (pieceLow + pieceHigh) * 0.5f;
        for (uint16_t vertex : piece.vertices)
        {
            piece.radius = std::max(piece.radius, length(packed(vertex) - piece.center));
        }
        const float at[3] = { piece.center.x, piece.center.y, piece.center.z };
        piece.code = mortonCode(at);
        pieces.push_back(std::move(piece));
    }
    // Half again as wide as a round patch of a full cluster's triangles, each of the mean area.
    const float meanArea = float(area / triangleCount) / (scale * scale);
    mergePieces(pieces, 1.5f * std::sqrt(float(CLUSTER_MAX_TRIANGLES) * meanArea / 3.14159265f));

    std::vector<std::vector<Vec3>> clusterNormals; // kept for the groups' cones
    for (const ClusterPiece& piece : pieces)
    {
        const std::vector<uint32_t>& triangles = piece.triangles;
        ClusterData cluster{};
        cluster.triangles = uint32_t(triangles.size());
        cluster.indexOffset = uint32_t(ordered.size() * sizeof(uint16_t));
        // A cluster's index data (see clusterVertex() in asrSceneCommon.glsl): one byte per
        // corner into the cluster's own vertex list, padded to two bytes; the list's length;
        // the list, geometry vertices in first-use order. A mesh-shader workgroup transforms
        // each listed vertex once.
        uint16_t list[CLUSTER_MAX_VERTICES];
        uint8_t corners[CLUSTER_MAX_TRIANGLES * 3 + 1] = {};
        uint32_t listed = 0;
        uint32_t cornerCount = 0;
        Vec3 boundLow{ 2.f, 2.f, 2.f };
        Vec3 boundHigh{ -2.f, -2.f, -2.f };
        for (uint32_t triangle : triangles)
        {
            for (uint32_t corner = 0; corner < 3; ++corner)
            {
                const uint16_t vertex = indices[triangle * 3 + corner];
                uint32_t local = 0;
                while (local < listed && list[local] != vertex)
                {
                    ++local;
                }
                if (local == listed)
                {
                    list[listed++] = vertex;
                    const Vec3 p = packed(vertex);
                    boundLow = { std::min(boundLow.x, p.x), std::min(boundLow.y, p.y), std::min(boundLow.z, p.z) };
                    boundHigh = { std::max(boundHigh.x, p.x), std::max(boundHigh.y, p.y), std::max(boundHigh.z, p.z) };
                }
                corners[cornerCount++] = uint8_t(local);
            }
        }
        for (uint32_t i = 0; i < cornerCount; i += 2)
        {
            ordered.push_back(uint16_t(corners[i] | (corners[i + 1] << 8)));
        }
        ordered.push_back(uint16_t(listed));
        ordered.insert(ordered.end(), list, list + listed);

        sReuseCorners += cornerCount;
        sReuseVertices += listed;
        ++sReuseClusters;
        uint32_t most = sReuseMostVertices.load();
        while (listed > most && !sReuseMostVertices.compare_exchange_weak(most, listed))
        {
        }
        if (weights)
        {
            // After the indices, which draws never read past: the joints that move the
            // cluster, so the skin pass bounds it from them alone. First their count, then
            // the most a vertex's weights sum strays from one, in 4/65535ths (rounded up, so
            // any sum of four weights fits).
            bool used[256] = {};
            uint32_t stray = 0;
            for (uint32_t triangle : triangles)
            {
                for (uint32_t corner = 0; corner < 3; ++corner)
                {
                    const SkinWeights& w = weights[indices[triangle * 3 + corner]];
                    int32_t sum = 0;
                    for (int k = 0; k < 4; ++k)
                    {
                        sum += w.weights[k];
                        used[w.joints[k]] = used[w.joints[k]] || w.weights[k] != 0;
                    }
                    stray = std::max(stray, uint32_t(std::abs(sum - 65535)));
                }
            }
            const size_t countAt = ordered.size();
            ordered.push_back(0);
            ordered.push_back(uint16_t((stray + 3) / 4));
            for (uint32_t joint = 0; joint < 256; ++joint)
            {
                if (used[joint])
                {
                    ordered.push_back(uint16_t(joint));
                    ++ordered[countAt];
                }
            }
        }
        if (ordered.size() % 2 != 0)
        {
            ordered.push_back(0); // the next cluster starts on four bytes, which shaders read in
        }

        const Vec3 middle = (boundLow + boundHigh) * 0.5f;
        float radius = 0.f;
        std::vector<Vec3> normals;
        normals.reserve(triangles.size());
        for (uint32_t triangle : triangles)
        {
            const Vec3 a = packed(indices[triangle * 3]);
            const Vec3 b = packed(indices[triangle * 3 + 1]);
            const Vec3 c = packed(indices[triangle * 3 + 2]);
            radius = std::max({ radius, length(a - middle), length(b - middle), length(c - middle) });
            const Vec3 facing = cross(b - a, c - a);
            if (dot(facing, facing) > 0.f)
            {
                normals.push_back(normalized(facing));
            }
        }
        // Packing moves vertices a little, so the sphere gets a margin of that size.
        radius += 2.f / 32767.f;

        cluster.center[0] = middle.x;
        cluster.center[1] = middle.y;
        cluster.center[2] = middle.z;
        cluster.radius = radius;
        cluster.cone = normalCone(normals);
        geometry.clusters.push_back(cluster);
        clusterNormals.push_back(std::move(normals));
    }

    // Groups of clusters that lie near each other: clusters in curve order, cut in runs.
    const size_t clusterCount = geometry.clusters.size();
    if (clusterCount > CLUSTERS_WITHOUT_GROUPS)
    {
        std::vector<uint32_t> order(clusterCount);
        std::vector<uint32_t> codes(clusterCount);
        for (uint32_t i = 0; i < clusterCount; ++i)
        {
            order[i] = i;
            codes[i] = mortonCode(geometry.clusters[i].center);
        }
        std::stable_sort(order.begin(), order.end(), [&codes](uint32_t a, uint32_t b) { return codes[a] < codes[b]; });
        std::vector<ClusterData> sorted(clusterCount);
        std::vector<std::vector<Vec3>> sortedNormals(clusterCount);
        for (size_t i = 0; i < clusterCount; ++i)
        {
            sorted[i] = geometry.clusters[order[i]];
            sortedNormals[i] = std::move(clusterNormals[order[i]]);
        }
        geometry.clusters = std::move(sorted);

        std::vector<Vec3> groupNormals;
        for (uint32_t first = 0; first < clusterCount; first += CLUSTER_GROUP_SIZE)
        {
            const uint32_t count = uint32_t(std::min<size_t>(CLUSTER_GROUP_SIZE, clusterCount - first));
            Vec3 low{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
            Vec3 high = low * -1.f;
            groupNormals.clear();
            for (uint32_t i = first; i < first + count; ++i)
            {
                const ClusterData& cluster = geometry.clusters[i];
                const Vec3 c{ cluster.center[0], cluster.center[1], cluster.center[2] };
                const Vec3 r{ cluster.radius, cluster.radius, cluster.radius };
                const Vec3 lowest = c - r;
                const Vec3 highest = c + r;
                low = { std::min(low.x, lowest.x), std::min(low.y, lowest.y), std::min(low.z, lowest.z) };
                high = { std::max(high.x, highest.x), std::max(high.y, highest.y), std::max(high.z, highest.z) };
                groupNormals.insert(groupNormals.end(), sortedNormals[i].begin(), sortedNormals[i].end());
            }
            const Vec3 middle = (low + high) * 0.5f;
            float radius = 0.f;
            for (uint32_t i = first; i < first + count; ++i)
            {
                const ClusterData& cluster = geometry.clusters[i];
                radius = std::max(radius, length(Vec3{ cluster.center[0], cluster.center[1], cluster.center[2] } - middle) + cluster.radius);
            }

            ClusterGroupData group{};
            group.center[0] = middle.x;
            group.center[1] = middle.y;
            group.center[2] = middle.z;
            group.radius = radius;
            group.cone = normalCone(groupNormals);
            group.firstCluster = first;
            group.clusterCount = count;
            geometry.groups.push_back(group);
        }
    }

    std::vector<PackedPosition> positions(vertexCount);
    std::vector<PackedAttributes> attributes(vertexCount);
    float radius = 0.f;
    for (uint32_t i = 0; i < vertexCount; ++i)
    {
        const Vec3 p = packed(i);
        radius = std::max(radius, length(p));
        positions[i] = { { snorm16(p.x), snorm16(p.y), snorm16(p.z) }, 0 };

        // A terrain point's morph (buildTerrainLod()): the spare word holds the coarser LOD's
        // rise in 14 bits of the same scale, over the LOD + 1 in 2 bits; 0 elsewhere.
        float tangent[4] = { vertices[i].tangent[0], vertices[i].tangent[1], vertices[i].tangent[2], vertices[i].tangent[3] };
        if (tangent[0] == 1.f && tangent[2] >= 1.f)
        {
            const float rise = std::clamp(tangent[1] / scale, -1.f, 1.f);
            const int32_t code = int32_t(tangent[2]) & 3;
            positions[i].unused =int16_t((int32_t(std::lround(rise * 8191.f)) * 4) | code);
            tangent[1] = 0.f;
            tangent[2] = 0.f;
        }

        PackedAttributes& out = attributes[i];
        octahedral(vertices[i].normal, out.normal);
        octahedral(tangent, out.tangent);
        out.tangent[1] = int16_t((out.tangent[1] & ~1) | (vertices[i].tangent[3] < 0.f ? 1 : 0));
        out.uv[0] = vertices[i].uv[0];
        out.uv[1] = vertices[i].uv[1];
    }
    geometry.radius = radius + 2.f / 32767.f;

    appendBytes(geometry.blob, ordered);
    geometry.blob.resize((geometry.blob.size() + 15) & ~size_t(15));
    geometry.positionsOffset = uint32_t(geometry.blob.size());
    if (weights)
    {
        // Skinned positions stay full floats. Layered meshes (lipstick, eyeliner) sit a few
        // microns above the skin, the snorm grid of a large object is coarser than that, and
        // the layers would fight in depth. See packedPosition() in asrSceneCommon.glsl.
        std::vector<FloatPosition> exact(vertexCount);
        for (uint32_t i = 0; i < vertexCount; ++i)
        {
            const Vec3 p = packed(i);
            exact[i] = { { p.x, p.y, p.z }, 1.f };
        }
        appendBytes(geometry.blob, exact);
    }
    else
    {
        appendBytes(geometry.blob, positions);
    }
    geometry.attributesOffset = uint32_t(geometry.blob.size());
    appendBytes(geometry.blob, attributes);
    geometry.vertexCount = vertexCount;
    if (weights)
    {
        // Right after the attributes, with no padding: shaders find them from the cluster's
        // attributes address and vertex count: see vertexCountOf() in asrSceneCommon.glsl.
        const size_t start = geometry.blob.size();
        geometry.blob.resize(start + size_t(vertexCount) * sizeof(SkinWeights));
        memcpy(geometry.blob.data() + start, weights, size_t(vertexCount) * sizeof(SkinWeights));
        geometry.skinned = true;

        // Each used joint's sphere: around the middle of its vertices' bounds, then as wide
        // as the farthest of them.
        constexpr uint32_t JOINTS = 256;
        std::vector<Vec3> jointLow(JOINTS, Vec3{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() });
        std::vector<Vec3> jointHigh(JOINTS, Vec3{ -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() });
        const auto eachUse = [&](auto&& use)
        {
            for (uint32_t i = 0; i < vertexCount; ++i)
            {
                for (int k = 0; k < 4; ++k)
                {
                    if (weights[i].weights[k] != 0)
                    {
                        use(weights[i].joints[k], positionOf(vertices[i]));
                    }
                }
            }
        };
        eachUse([&](uint32_t joint, const Vec3& p)
        {
            Vec3& l = jointLow[joint];
            Vec3& h = jointHigh[joint];
            l = { std::min(l.x, p.x), std::min(l.y, p.y), std::min(l.z, p.z) };
            h = { std::max(h.x, p.x), std::max(h.y, p.y), std::max(h.z, p.z) };
        });
        std::vector<float> jointRadius(JOINTS, 0.f);
        eachUse([&](uint32_t joint, const Vec3& p)
        {
            jointRadius[joint] = std::max(jointRadius[joint], length(p - (jointLow[joint] + jointHigh[joint]) * 0.5f));
        });
        for (uint32_t joint = 0; joint < JOINTS; ++joint)
        {
            if (jointLow[joint].x <= jointHigh[joint].x)
            {
                const Vec3 middle = (jointLow[joint] + jointHigh[joint]) * 0.5f;
                geometry.jointSpheres.push_back({ joint, { middle.x, middle.y, middle.z }, jointRadius[joint] });
            }
        }
    }
    return geometry;
}

uint32_t sceneTime(std::chrono::steady_clock::time_point time)
{
    return uint32_t(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count()));
}

void uvTransformRows(float c, float s, float scaleS, float scaleT, float offsetS, float offsetT, float row0[3], float row1[3])
{
    row0[0] = scaleS * c;
    row0[1] = scaleS * s;
    row0[2] = -0.5f * scaleS * (c + s) + offsetS + 0.5f;
    row1[0] = -scaleT * s;
    row1[1] = scaleT * c;
    row1[2] = 0.5f * scaleT * (s - c) + offsetT + 0.5f;
}

void textureAnimRows(const TextureAnimDesc& anim, std::chrono::steady_clock::time_point time, float row0[3], float row1[3])
{
    const uint32_t mode = anim.mode;
    const bool smooth = (mode & TEXTURE_ANIM_SMOOTH) != 0;
    const bool loop = (mode & TEXTURE_ANIM_LOOP) != 0;
    const float frames = anim.length != 0.f ? anim.length : std::max(1.f, anim.sizeX * anim.sizeY);
    float full = frames;
    if (mode & TEXTURE_ANIM_PING_PONG)
    {
        full = smooth ? 2.f * frames : std::max(1.f, loop ? 2.f * frames - 2.f : 2.f * frames - 1.f);
    }

    // In double: an animation can run for hours.
    const int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
    double counter = double(anim.counter) + double(now - anim.at) * 1e-6 * double(anim.rate);
    counter = loop ? std::fmod(counter, double(full)) : std::min(double(full) - 1.0, counter);
    float frame = float(counter);
    if (!smooth)
    {
        frame = std::min(full - 1.f, std::floor(frame + 0.01f));
    }
    if ((mode & TEXTURE_ANIM_PING_PONG) && frame >= frames)
    {
        frame = smooth ? frames - (frame - frames) : (frames - 1.99f) - (frame - frames);
    }
    if (mode & TEXTURE_ANIM_REVERSE)
    {
        frame = smooth ? frames - frame : (frames - 0.99f) - frame;
    }
    frame += anim.start;
    if (!smooth)
    {
        frame = std::floor(frame + 0.5f);
    }

    float rotation = anim.rotation;
    float scaleS = anim.scaleS;
    float scaleT = anim.scaleT;
    float offsetS = anim.offsetS;
    float offsetT = anim.offsetT;
    if (mode & TEXTURE_ANIM_ROTATE)
    {
        rotation = frame;
    }
    else if (mode & TEXTURE_ANIM_SCALE)
    {
        scaleS = frame;
        scaleT = frame;
    }
    else if (anim.sizeX != 0.f && anim.sizeY != 0.f)
    {
        scaleS = 1.f / anim.sizeX;
        scaleT = 1.f / anim.sizeY;
        const float column = std::fmod(frame, anim.sizeX);
        const float row = float(int32_t(frame / anim.sizeX));
        offsetS = -0.5f + 0.5f * scaleS + column * scaleS;
        offsetT = 0.5f - 0.5f * scaleT - row * scaleT;
    }
    else
    {
        // A strip with no grid moves by whole textures and keeps the face's scale.
        offsetS = frame;
        offsetT = 0.f;
    }
    uvTransformRows(std::cos(rotation), std::sin(rotation), scaleS, scaleT, offsetS, offsetT, row0, row1);
}

namespace
{

// The height of a terrain LOD of this step at grid point (x, y): its surface as
// buildTerrainLod() triangulates it, regular cells split from (x1, y0) to (x0, y1), cells on
// the patch's border fanned from their centre over every border point.
float terrainLodHeight(const TerrainGrid& grid, uint32_t step, uint32_t x, uint32_t y)
{
    const uint32_t points = grid.size + 1;
    const auto h = [&](uint32_t px, uint32_t py) { return grid.heights[size_t(py) * points + px]; };
    const uint32_t cells = grid.size / step;
    const uint32_t cx = std::min(x / step, cells - 1);
    const uint32_t cy = std::min(y / step, cells - 1);
    const uint32_t x0 = cx * step;
    const uint32_t y0 = cy * step;
    const uint32_t x1 = x0 + step;
    const uint32_t y1 = y0 + step;
    const float u = float(x - x0) / float(step);
    const float v = float(y - y0) / float(step);
    const bool border = y0 == 0 || x1 == grid.size || y1 == grid.size || x0 == 0;
    if (!border)
    {
        return u + v <= 1.f ? h(x0, y0) + u * (h(x1, y0) - h(x0, y0)) + v * (h(x0, y1) - h(x0, y0))
                            : h(x1, y1) * (u + v - 1.f) + h(x1, y0) * (1.f - v) + h(x0, y1) * (1.f - u);
    }
    if (x == x0 || x == x1 || y == y0 || y == y1)
    {
        // On the cell's edge: exact on a border edge, which keeps every point, else on the
        // straight edge between the cell's corners.
        if ((y == y0 && y0 == 0) || (y == y1 && y1 == grid.size) || (x == x0 && x0 == 0) || (x == x1 && x1 == grid.size))
        {
            return h(x, y);
        }
        return y == y0 || y == y1 ? h(x0, y) + u * (h(x1, y) - h(x0, y)) : h(x, y0) + v * (h(x, y1) - h(x, y0));
    }
    // Inside a fanned cell: the fan's sectors are split by the diagonals, so the point is in
    // the triangle of the centre and the nearest edge's ring points around where the ray from
    // the centre meets that edge: its two corners, or two neighbouring points on a border edge.
    const float du = u - 0.5f;
    const float dv = v - 0.5f;
    const float centre = h(x0 + step / 2, y0 + step / 2);
    const auto edgeAt = [&](bool alongX, uint32_t fixed, bool fine, float t)
    {
        const float at = t * float(step);
        const uint32_t lo = fine ? std::min(uint32_t(at), step - 1) : 0;
        const uint32_t hi = fine ? lo + 1 : step;
        const float f = (at - float(lo)) / float(hi - lo);
        const float a = alongX ? h(x0 + lo, fixed) : h(fixed, y0 + lo);
        const float b = alongX ? h(x0 + hi, fixed) : h(fixed, y0 + hi);
        return a + f * (b - a);
    };
    if (std::abs(du) >= std::abs(dv))
    {
        const uint32_t ex = du > 0.f ? x1 : x0;
        const bool fine = ex == 0 || ex == grid.size;
        const float edge = edgeAt(false, ex, fine, 0.5f + dv / (2.f * std::abs(du)));
        return centre + (edge - centre) * (2.f * std::abs(du));
    }
    const uint32_t ey = dv > 0.f ? y1 : y0;
    const bool fine = ey == 0 || ey == grid.size;
    const float edge = edgeAt(true, ey, fine, 0.5f + du / (2.f * std::abs(dv)));
    return centre + (edge - centre) * (2.f * std::abs(dv));
}

} // namespace

void buildTerrainLod(const TerrainGrid& grid, uint32_t step, std::vector<SceneVertex>& vertices, std::vector<uint16_t>& indices)
{
    // Geomorphing: each point carries the next coarser LOD's height there, which the GPU
    // blends to as the patch nears its switch (asrSceneCommon.glsl, terrainMorphed()), so
    // the switch moves nothing. Edge points are in every LOD and stay. Carried to
    // buildGeometry() in the tangent, which is (1, 0, 0) on terrain: tangent[1] the rise,
    // tangent[2] the LOD + 1 (impossible in a unit tangent along x).
    const bool morphs = step * 4 <= grid.size;
    uint32_t lod = 0;
    while ((1u << lod) < step)
    {
        ++lod;
    }
    vertices.clear();
    indices.clear();
    const uint32_t points = grid.size + 1;
    std::vector<int32_t> made(size_t(points) * points, -1);
    const auto vertex = [&](uint32_t x, uint32_t y) -> uint16_t
    {
        const size_t at = size_t(y) * points + x;
        if (made[at] < 0)
        {
            made[at] = int32_t(vertices.size());
            SceneVertex v{};
            v.position[0] = grid.origin[0] + float(x) * grid.spacing;
            v.position[1] = grid.origin[1] + float(y) * grid.spacing;
            v.position[2] = grid.heights[at];
            memcpy(v.normal, grid.normals + at * 3, sizeof(v.normal));
            v.tangent[0] = 1.f; // x runs east, as the ground's UVs
            v.tangent[3] = 1.f;
            if (morphs)
            {
                v.tangent[1] = terrainLodHeight(grid, step * 2, x, y) - v.position[2];
                v.tangent[2] = float(lod + 1);
            }
            v.uv[0] = grid.blends[at * 2];
            v.uv[1] = grid.blends[at * 2 + 1];
            vertices.push_back(v);
        }
        return uint16_t(made[at]);
    };

    // Counter-clockwise seen from above, as the front of an upward face.
    const uint32_t cells = grid.size / step;
    std::vector<uint16_t> ring;
    for (uint32_t cy = 0; cy < cells; ++cy)
    {
        for (uint32_t cx = 0; cx < cells; ++cx)
        {
            const uint32_t x0 = cx * step;
            const uint32_t y0 = cy * step;
            const uint32_t x1 = x0 + step;
            const uint32_t y1 = y0 + step;
            const bool south = y0 == 0;
            const bool east = x1 == grid.size;
            const bool north = y1 == grid.size;
            const bool west = x0 == 0;
            if (step == 1 || !(south || east || north || west))
            {
                const uint16_t a = vertex(x0, y0);
                const uint16_t b = vertex(x1, y0);
                const uint16_t c = vertex(x0, y1);
                const uint16_t d = vertex(x1, y1);
                indices.insert(indices.end(), { a, b, c, b, d, c });
                continue;
            }

            // Round the cell, with every point of the edges that lie on the patch's border.
            ring.clear();
            for (uint32_t x = x0; x < x1; x += south ? 1 : step)
            {
                ring.push_back(vertex(x, y0));
            }
            for (uint32_t y = y0; y < y1; y += east ? 1 : step)
            {
                ring.push_back(vertex(x1, y));
            }
            for (uint32_t x = x1; x > x0; x -= north ? 1 : step)
            {
                ring.push_back(vertex(x, y1));
            }
            for (uint32_t y = y1; y > y0; y -= west ? 1 : step)
            {
                ring.push_back(vertex(x0, y));
            }
            const uint16_t centre = vertex(x0 + step / 2, y0 + step / 2);
            for (size_t i = 0; i < ring.size(); ++i)
            {
                indices.insert(indices.end(), { centre, ring[i], ring[(i + 1) % ring.size()] });
            }
        }
    }
}

SceneCamera3D makeCamera(const float eye[3], const float target[3], float verticalFovRadians, float aspect, float nearClip)
{
    const Vec3 forward = normalized(Vec3{ target[0] - eye[0], target[1] - eye[1], target[2] - eye[2] });
    const Vec3 side = normalized(cross(forward, Vec3{ 0.f, 0.f, 1.f }));
    const Vec3 up = cross(side, forward);
    const float forwardAxis[3] = { forward.x, forward.y, forward.z };
    const float upAxis[3] = { up.x, up.y, up.z };
    return makeCameraFromAxes(eye, forwardAxis, upAxis, verticalFovRadians, aspect, nearClip, 0.f);
}

SceneCamera3D makeCameraFromAxes(const float eye[3], const float forwardAxis[3], const float upAxis[3], float verticalFovRadians, float aspect,
                                 float nearClip, float farClip)
{
    const Vec3 position{ eye[0], eye[1], eye[2] };
    const Vec3 forward{ forwardAxis[0], forwardAxis[1], forwardAxis[2] };
    const Vec3 up{ upAxis[0], upAxis[1], upAxis[2] };
    const Vec3 side = cross(forward, up);

    const float focal = 1.f / std::tan(verticalFovRadians * 0.5f);
    // Columns of the view matrix: world axes and translation in camera space, looking down -Z.
    const float viewColumns[4][4] = { { side.x, up.x, -forward.x, 0.f },
                                      { side.y, up.y, -forward.y, 0.f },
                                      { side.z, up.z, -forward.z, 0.f },
                                      { -dot(side, position), -dot(up, position), dot(forward, position), 1.f } };

    SceneCamera3D camera{};
    float* m = camera.viewProjection;
    for (int c = 0; c < 4; ++c)
    {
        const float* view = viewColumns[c];
        m[c * 4 + 0] = view[0] * focal / aspect;
        m[c * 4 + 1] = -view[1] * focal;
        m[c * 4 + 2] = view[3] * nearClip;
        m[c * 4 + 3] = -view[2];
        for (int row = 0; row < 3; ++row)
        {
            camera.viewRows[row][c] = view[row];
        }
    }
    camera.position[0] = eye[0];
    camera.position[1] = eye[1];
    camera.position[2] = eye[2];
    camera.focal[0] = focal / aspect;
    camera.focal[1] = focal;
    camera.nearClip = nearClip;
    camera.lodScale = 1.f;
    camera.farClip = farClip;
    return camera;
}

GpuSceneCounts sceneCountsTemplate()
{
    GpuSceneCounts counts{};
    for (uint32_t list = 0; list < SCENE_LISTS; ++list)
    {
        const uint32_t vertices = CLUSTER_BUCKET_TRIANGLES[list % CLUSTER_BUCKETS] * 3;
        counts.early[list].vertexCount = vertices;
        counts.late[list].vertexCount = vertices;
        counts.shadow[list].vertexCount = vertices;
        counts.shadowMoving[list].vertexCount = vertices;
    }
    counts.selection.vertexCount = CLUSTER_BUCKET_TRIANGLES[CLUSTER_BUCKETS - 1] * 3; // one draw for every size

    for (GpuWorkCount* work : { &counts.retest, &counts.groups[0], &counts.groups[1], &counts.shadowGroups, &counts.shadowMovingGroups, &counts.skinWork[0],
                              &counts.skinWork[1], &counts.skinWork[2] })
    {
        work->groups[1] = 1;
        work->groups[2] = 1;
    }
    counts.starDraw.vertexCount = 6; // a sprite
    return counts;
}

uint32_t pyramidLayout(uint32_t width, uint32_t height, uint32_t offsets[PYRAMID_MAX_LEVELS], uint32_t& levels)
{
    uint32_t total = 0;
    levels = 0;
    for (uint32_t level = 1; level <= PYRAMID_MAX_LEVELS; ++level)
    {
        const uint32_t levelWidth = pyramidLevelSize(width, level);
        const uint32_t levelHeight = pyramidLevelSize(height, level);
        offsets[level - 1] = total;
        total += levelWidth * levelHeight;
        levels = level;
        if (levelWidth == 1 && levelHeight == 1)
        {
            break;
        }
    }
    return total;
}

bool cursorPoint(const GpuSceneView& view, const GpuSceneCounts& counts, float point[3])
{
    // Hair, lace or glass in front of a solid surface comes first.
    const float along = counts.cursorLayer > 0.f ? counts.cursorLayer : counts.cursorSolid;
    if (!(along > 0.f))
    {
        return false;
    }
    // As viewDirection() in asrSceneCommon.glsl, at the pixel's centre.
    const float x = ((view.cursor[0] + 0.5f) * 2.f * view.pixelSize[2] - 1.f - view.centre[0]) / view.projection[0];
    const float y = ((view.cursor[1] + 0.5f) * 2.f * view.pixelSize[3] - 1.f - view.centre[1]) / view.projection[1];
    for (int i = 0; i < 3; ++i)
    {
        point[i] = view.camera[i] + along * (x * view.viewRows[0][i] - y * view.viewRows[1][i] - view.viewRows[2][i]);
    }
    return true;
}

void fillSceneView(GpuSceneView& view, const SceneCamera3D& camera, const SceneCamera3D* previous, uint32_t width, uint32_t height)
{
    memcpy(view.viewProjection, camera.viewProjection, sizeof(view.viewProjection));
    view.camera[0] = camera.position[0];
    view.camera[1] = camera.position[1];
    view.camera[2] = camera.position[2];
    view.camera[3] = 1.f;
    memcpy(view.viewRows, camera.viewRows, sizeof(view.viewRows));
    view.projection[0] = camera.focal[0];
    view.projection[1] = camera.focal[1];
    view.projection[2] = camera.nearClip;
    view.projection[3] = camera.lodScale;
    if (previous)
    {
        memcpy(view.previousRows, previous->viewRows, sizeof(view.previousRows));
        view.previousProjection[0] = previous->focal[0];
        view.previousProjection[1] = previous->focal[1];
        view.previousProjection[2] = previous->nearClip;
        view.previousProjection[3] = 1.f;
        view.centre[2] = previous->centre[0];
        view.centre[3] = previous->centre[1];
    }
    view.centre[0] = camera.centre[0];
    view.centre[1] = camera.centre[1];
    view.whole[0] = camera.focal[0] / camera.tiles[0];
    view.whole[1] = camera.focal[1] / camera.tiles[1];
    view.whole[2] = float(width) * camera.tiles[0];
    view.whole[3] = float(height) * camera.tiles[1];
    view.cursor[0] = std::floor(camera.cursor[0] * float(width));
    view.cursor[1] = std::floor(camera.cursor[1] * float(height));
    view.cursor[2] = camera.cursor[0];
    view.cursor[3] = camera.cursor[1];
    pyramidLayout(width, height, view.pyramidOffset, view.pyramidLevels);

    // Each plane comes from the clip rule it stands for, as a sum over the matrix rows.
    const float* m = camera.viewProjection;
    const auto row = [m](int index, float out[4])
    {
        for (int c = 0; c < 4; ++c)
        {
            out[c] = m[c * 4 + index];
        }
    };
    float x[4], y[4], z[4], w[4];
    row(0, x);
    row(1, y);
    row(2, z);
    row(3, w);
    for (int c = 0; c < 4; ++c)
    {
        view.planes[0][c] = w[c] + x[c];
        view.planes[1][c] = w[c] - x[c];
        view.planes[2][c] = w[c] + y[c];
        view.planes[3][c] = w[c] - y[c];
        view.planes[4][c] = w[c] - z[c]; // reversed depth: z <= w is the near plane
    }
    for (int plane = 0; plane < 5; ++plane)
    {
        float* value = view.planes[plane];
        const float size = std::sqrt(value[0] * value[0] + value[1] * value[1] + value[2] * value[2]);
        for (int c = 0; c < 4; ++c)
        {
            value[c] /= size;
        }
    }

    // Reversed depth has no far plane of its own, and everything passes this one. The limit
    // is farClip, a distance: a plane would reach further at the sides of a wide view.
    view.planes[5][3] = 1.f;
    view.farClip = camera.farClip;
    view.pixelSize[0] = float(width);
    view.pixelSize[1] = float(height);
    view.pixelSize[2] = 1.f / float(width);
    view.pixelSize[3] = 1.f / float(height);
}

MeshDrawParts meshDrawParts(const GpuSceneView& view)
{
    auto parts = [](uint32_t room) { return uint8_t(std::clamp<uint32_t>((room + MESH_PART - 1) / MESH_PART, 1, MESH_PARTS)); };
    MeshDrawParts result;
    for (uint32_t list = 0; list < SCENE_LISTS; ++list)
    {
        const uint32_t end = list + 1 < SCENE_LISTS ? view.listBase[list + 1] : view.visibleEnd;
        result.camera[list] = parts(end - view.listBase[list]);
    }
    result.shadow = parts(view.shadowListEnd);
    return result;
}

void fillShadowView(GpuSceneView& view, uint32_t cascades, uint32_t mapSize, float distance, uint64_t shadowViews, uint64_t shadowLists)
{
    view.shadowCascades = std::min(cascades, SHADOW_CASCADES);
    const float wanted = std::clamp(distance, 4.f, SHADOW_DISTANCE_MAX);
    view.shadowDistance = view.farClip > 0.f ? std::min(wanted, view.farClip) : wanted; // farClip 0: no limit
    view.shadowResolution = float(mapSize);
    view.shadowViews = shadowViews;
    view.shadowLists = shadowLists;
}

SceneQueue::SceneQueue() = default;

uint32_t SceneQueue::addGeometry(GeometryData&& data, uint32_t coarser, float coarserAt)
{
    GeometryCommand command;
    command.data = std::move(data);
    command.coarser = coarser;
    command.coarserAt = coarserAt;

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mFreeGeometries.empty())
    {
        command.id = mFreeGeometries.back();
        mFreeGeometries.pop_back();
    }
    else
    {
        command.id = mNextGeometry++;
    }
    const uint32_t id = command.id;
    mCommands.geometries.push_back(std::move(command));
    return id;
}

void SceneQueue::removeGeometry(uint32_t id)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.removedGeometries.push_back(id);
    }
}

uint32_t SceneQueue::addMaterial(const MaterialDesc& desc)
{
    std::lock_guard<std::mutex> lock(mMutex);
    uint32_t id = 0;
    if (!mFreeMaterials.empty())
    {
        id = mFreeMaterials.back();
        mFreeMaterials.pop_back();
    }
    else
    {
        id = mNextMaterial++;
    }
    mCommands.materials.push_back({ id, desc });
    return id;
}

void SceneQueue::setMaterial(uint32_t id, const MaterialDesc& desc)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mCommands.materials.push_back({ id, desc });
}

void SceneQueue::removeMaterial(uint32_t id)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.removedMaterials.push_back(id);
    }
}

uint32_t SceneQueue::addTerrain(const TerrainDesc& desc)
{
    std::lock_guard<std::mutex> lock(mMutex);
    uint32_t id = 0;
    if (!mFreeTerrains.empty())
    {
        id = mFreeTerrains.back();
        mFreeTerrains.pop_back();
    }
    else
    {
        id = mNextTerrain++;
    }
    mCommands.terrains.push_back({ id, desc });
    return id;
}

void SceneQueue::setTerrain(uint32_t id, const TerrainDesc& desc)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mCommands.terrains.push_back({ id, desc });
}

void SceneQueue::removeTerrain(uint32_t id)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.removedTerrains.push_back(id);
    }
}

uint32_t SceneQueue::addInstance(const InstanceDesc& desc)
{
    InstanceCommand command;
    command.desc = desc;

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mFreeInstances.empty())
    {
        command.id = mFreeInstances.back();
        mFreeInstances.pop_back();
    }
    else
    {
        command.id = mNextInstance++;
    }
    const uint32_t id = command.id;
    mCommands.instances.push_back(command);
    return id;
}

void SceneQueue::setInstance(uint32_t id, const InstanceDesc& desc)
{
    InstanceCommand command;
    command.id = id;
    command.desc = desc;

    std::lock_guard<std::mutex> lock(mMutex);
    mCommands.instances.push_back(command);
}

void SceneQueue::removeInstance(uint32_t id)
{
    InstanceCommand command;
    command.type = InstanceCommand::Type::Remove;
    command.id = id;

    std::lock_guard<std::mutex> lock(mMutex);
    mCommands.instances.push_back(command);
}

uint32_t SceneQueue::addSkeleton(uint32_t jointCount)
{
    SkeletonCommand command;
    command.jointCount = std::max(jointCount, 1u);

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mFreeSkeletons.empty())
    {
        command.id = mFreeSkeletons.back();
        mFreeSkeletons.pop_back();
    }
    else
    {
        command.id = mNextSkeleton++;
    }
    const uint32_t id = command.id;
    mCommands.skeletons.push_back(std::move(command));
    return id;
}

void SceneQueue::poseSkeleton(uint32_t id, const float* rows, uint32_t jointCount, std::chrono::steady_clock::time_point time,
                              std::chrono::microseconds interpolate)
{
    if (id == 0 || jointCount == 0)
    {
        return;
    }
    SkeletonCommand command;
    command.id = id;
    command.rows.assign(rows, rows + size_t(jointCount) * 12);
    command.time = sceneTime(time);
    command.interpolate = uint32_t(std::max<int64_t>(0, interpolate.count()));

    std::lock_guard<std::mutex> lock(mMutex);
    mCommands.skeletons.push_back(std::move(command));
}

void SceneQueue::setSkeletonResident(uint32_t id, bool resident)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.residentSkeletons.emplace_back(id, resident);
    }
}

void SceneQueue::setSkeletonFullDetail(uint32_t id, bool full)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.fullDetailSkeletons.emplace_back(id, full);
    }
}

void SceneQueue::removeSkeleton(uint32_t id)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.removedSkeletons.push_back(id);
    }
}

uint32_t SceneQueue::addSkin(SkinDesc&& desc)
{
    SkinCommand command;
    command.desc = std::move(desc);

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mFreeSkins.empty())
    {
        command.id = mFreeSkins.back();
        mFreeSkins.pop_back();
    }
    else
    {
        command.id = mNextSkin++;
    }
    const uint32_t id = command.id;
    mCommands.skins.push_back(std::move(command));
    return id;
}

void SceneQueue::removeSkin(uint32_t id)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.removedSkins.push_back(id);
    }
}

void SceneQueue::take(SceneCommands& commands)
{
    std::lock_guard<std::mutex> lock(mMutex);
    std::swap(commands, mCommands);
}

void SceneQueue::setProbes(std::vector<ProbeVolume>&& probes)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mProbeVolumes = std::move(probes);
    mProbesSet = true;
}

void SceneQueue::setLights(LightSet&& lights)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mLights = std::move(lights);
    mLightsSet = true;
}

bool SceneQueue::takeLights(LightSet& lights)
{
    std::lock_guard<std::mutex> lock(mMutex);
    const bool set = mLightsSet;
    if (set)
    {
        std::swap(lights, mLights);
        mLightsSet = false;
    }
    return set;
}

bool SceneQueue::takeProbes(std::vector<ProbeVolume>& probes)
{
    std::lock_guard<std::mutex> lock(mMutex);
    const bool set = mProbesSet;
    if (set)
    {
        std::swap(probes, mProbeVolumes);
        mProbesSet = false;
    }
    return set;
}

uint32_t SceneQueue::reserveGeometry()
{
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mFreeGeometries.empty())
    {
        const uint32_t id = mFreeGeometries.back();
        mFreeGeometries.pop_back();
        return id;
    }
    return mNextGeometry++;
}

uint32_t SceneQueue::reserveInstance()
{
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mFreeInstances.empty())
    {
        const uint32_t id = mFreeInstances.back();
        mFreeInstances.pop_back();
        return id;
    }
    return mNextInstance++;
}

uint32_t SceneQueue::takeId(std::vector<uint32_t>& free, uint32_t& next)
{
    if (!free.empty())
    {
        const uint32_t id = free.back();
        free.pop_back();
        return id;
    }
    return next++;
}

uint32_t SceneQueue::addMorphSet(MorphSetDesc&& desc)
{
    MorphSetCommand command;
    command.desc = std::move(desc);
    std::lock_guard<std::mutex> lock(mMutex);
    command.id = takeId(mFreeMorphSets, mNextMorphSet);
    const uint32_t id = command.id;
    mCommands.morphSets.push_back(std::move(command));
    return id;
}

void SceneQueue::removeMorphSet(uint32_t id)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.removedMorphSets.push_back(id);
    }
}

uint32_t SceneQueue::addMorph(uint32_t set)
{
    MorphCommand command;
    command.set = set;
    std::lock_guard<std::mutex> lock(mMutex);
    command.id = takeId(mFreeMorphs, mNextMorph);
    const uint32_t id = command.id;
    mCommands.morphs.push_back(std::move(command));
    return id;
}

void SceneQueue::setMorphWeights(uint32_t id, const float* weights, uint32_t count)
{
    MorphCommand command;
    command.id = id;
    command.values.assign(weights, weights + count);
    std::lock_guard<std::mutex> lock(mMutex);
    mCommands.morphs.push_back(std::move(command));
}

void SceneQueue::setMorphMask(uint32_t id, uint32_t target, const float* values, uint32_t count)
{
    MorphCommand command;
    command.id = id;
    command.target = target;
    command.values.assign(values, values + count);
    std::lock_guard<std::mutex> lock(mMutex);
    mCommands.morphs.push_back(std::move(command));
}

void SceneQueue::removeMorph(uint32_t id)
{
    if (id != 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mCommands.removedMorphs.push_back(id);
    }
}

void SceneQueue::releaseMorphSet(uint32_t id)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeMorphSets.push_back(id);
}

void SceneQueue::releaseMorph(uint32_t id)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeMorphs.push_back(id);
}

void SceneQueue::releaseSkeleton(uint32_t id)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeSkeletons.push_back(id);
}

void SceneQueue::releaseSkin(uint32_t id)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeSkins.push_back(id);
}

void SceneQueue::releaseGeometry(uint32_t id)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeGeometries.push_back(id);
}

void SceneQueue::releaseInstance(uint32_t id)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeInstances.push_back(id);
}

void SceneQueue::releaseMaterial(uint32_t id)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeMaterials.push_back(id);
}

void SceneQueue::releaseTerrain(uint32_t id)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeTerrains.push_back(id);
}

} // namespace asr
