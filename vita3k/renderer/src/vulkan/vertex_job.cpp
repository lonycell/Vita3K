// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <renderer/vulkan/vertex_job.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

namespace renderer::vulkan {

void DrawUniformState::bind_vertex_block(int block, Ptr<uint8_t> data, uint32_t size) {
    if (block == SCE_GXM_UNIFORM_BUFFER_OFFSET)
        matrices = { data, size };
    else if (block == SCE_GXM_UNIFORM_BUFFER_OFFSET + 1)
        output = data;
}

namespace {

struct Vertex {
    float position[3];
    float normal[3];
};

struct Influences {
    float weights[4];
    uint32_t bones[4];
};

struct Bone {
    float rows[3][4];
};

// Unity vertex job 5120b121. Attribute order can vary between patched programs.
bool matches_layout(const SceGxmVertexProgram &program) {
    if (program.streams.size() != 2 || program.attributes.size() != 4
        || program.streams[0].stride != sizeof(Vertex) || program.streams[1].stride != sizeof(Influences))
        return false;

    for (const auto &stream : program.streams) {
        if (stream.indexSource != SCE_GXM_INDEX_SOURCE_EACH_VERTEX_16BIT && stream.indexSource != SCE_GXM_INDEX_SOURCE_EACH_VERTEX_32BIT)
            return false;
    }

    const auto has_attribute = [&](uint16_t stream, uint16_t offset, uint8_t components) {
        return std::any_of(program.attributes.begin(), program.attributes.end(), [&](const SceGxmVertexAttribute &attr) {
            return attr.streamIndex == stream && attr.offset == offset && attr.componentCount == components
                && (attr.format == SCE_GXM_ATTRIBUTE_FORMAT_F32 || attr.format == SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED);
        });
    };
    return has_attribute(0, offsetof(Vertex, position), 3) && has_attribute(0, offsetof(Vertex, normal), 3)
        && has_attribute(1, offsetof(Influences, weights), 4) && has_attribute(1, offsetof(Influences, bones), 4);
}

bool valid_range(const MemState &mem, Address start, size_t size) {
    // is_valid_addr_range rounds its exclusive end up to a guest page.
    constexpr Address last_page = std::numeric_limits<Address>::max() - (KiB(4) - 1);
    return start >= mem.host_page_size && start < last_page && size && size <= last_page - start
        && is_valid_addr_range(mem, start, start + size);
}

template <typename T>
T load(const uint8_t *data, size_t index) {
    T value;
    std::memcpy(&value, data + index * sizeof(T), sizeof(T));
    return value;
}

} // namespace

bool try_cpu_vertex_job_skin(const GxmRecordState &record, const DrawUniformState &uniforms,
    SceGxmIndexFormat format, Ptr<void> indices, size_t count, uint32_t instance_count, MemState &mem) {
    const auto &program = *record.vertex_program.get(mem);
    const auto *gxp = program.program.get(mem);
    if (!gxp || !(gxp->program_flags & SCE_GXM_PROGRAM_FLAG_BUFFER_STORE) || instance_count != 1 || !matches_layout(program))
        return false;

    const auto &vertices = record.vertex_streams[0];
    const auto &influences = record.vertex_streams[1];
    const auto &matrices = uniforms.matrices;
    if (!count || (format != SCE_GXM_INDEX_FORMAT_U16 && format != SCE_GXM_INDEX_FORMAT_U32))
        return false;

    // Stream sizes include the largest submitted index. The output is a vertex
    // buffer and may be much larger than the GXP uniform upload limit.
    const size_t index_size = format == SCE_GXM_INDEX_FORMAT_U16 ? sizeof(uint16_t) : sizeof(uint32_t);
    {
        const std::lock_guard lock(mem.generation_mutex);
        if (!valid_range(mem, indices.address(), count * index_size)
            || !valid_range(mem, vertices.data.address(), vertices.size)
            || !valid_range(mem, influences.data.address(), influences.size)
            || !valid_range(mem, matrices.data.address(), matrices.size)
            || !valid_range(mem, uniforms.output.address(), vertices.size))
            return false;
    }

    const auto *index_data = indices.cast<const uint8_t>().get(mem);
    const auto *input = vertices.data.get(mem);
    const auto *weights = influences.data.get(mem);
    const auto *bones = matrices.data.get(mem);
    const size_t capacity = std::min(vertices.size / sizeof(Vertex), influences.size / sizeof(Influences));

    // Stage the job so that a late invalid index leaves guest memory intact.
    // This also prevents duplicate indices from transforming an in-place vertex twice.
    struct Result {
        uint32_t index;
        Vertex vertex;
    };
    std::vector<Result> results;
    results.reserve(count);
    bool has_weights = false;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t v = format == SCE_GXM_INDEX_FORMAT_U16 ? load<uint16_t>(index_data, i) : load<uint32_t>(index_data, i);
        if (v >= capacity)
            return false;

        const Vertex in = load<Vertex>(input, v);
        const Influences blend = load<Influences>(weights, v);
        Vertex out{};
        float sum = 0.f;
        for (int k = 0; k < 4; ++k) {
            const float w = blend.weights[k];
            // Unity can leave arbitrary indices in unused lanes.
            if (w == 0.f)
                continue;
            if (!(w >= -0.02f && w <= 1.02f) || blend.bones[k] >= matrices.size / sizeof(Bone))
                return false;

            sum += w;
            const Bone bone = load<Bone>(bones, blend.bones[k]);
            for (int r = 0; r < 3; ++r) {
                const auto &row = bone.rows[r];
                out.position[r] += w * (row[0] * in.position[0] + row[1] * in.position[1] + row[2] * in.position[2] + row[3]);
                out.normal[r] += w * (row[0] * in.normal[0] + row[1] * in.normal[1] + row[2] * in.normal[2]);
            }
        }

        if (sum != 0.f) {
            if (!(sum > 0.85f && sum < 1.15f))
                return false;
            has_weights = true;
        }
        results.push_back({ v, out });
    }

    if (!has_weights)
        return false;

    auto *output = uniforms.output.get(mem);
    for (const auto &result : results)
        std::memcpy(output + result.index * sizeof(Vertex), &result.vertex, sizeof(Vertex));
    return true;
}

bool reads_skinned_stream(const GxmRecordState &record, std::span<const GXMStreamInfo> outputs) {
    if (outputs.empty())
        return false;

    for (const auto &stream : record.vertex_streams) {
        if (!stream.data || !stream.size)
            continue;
        const uint64_t start = stream.data.address();
        for (const auto &output : outputs) {
            const uint64_t base = output.data.address();
            if (start < base + output.size && base < start + stream.size)
                return true;
        }
    }
    return false;
}

} // namespace renderer::vulkan
