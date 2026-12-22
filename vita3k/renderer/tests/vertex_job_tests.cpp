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

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <limits>

namespace renderer::vulkan {
namespace {

using Vertex = std::array<float, 6>;
struct Blend {
    float weights[4];
    uint32_t indices[4];
};

class VertexJob : public testing::Test {
protected:
    MemState mem{};
    GxmRecordState record{};
    DrawUniformState uniforms;
    SceGxmVertexProgram *program = nullptr;
    static constexpr Address matrices = 0x2000;
    static constexpr Address indices = 0x3000;
    static constexpr Address vertices = 0x4000;
    static constexpr Address weights = 0x8000;
    static constexpr Address output = 0xc000;

    template <typename T>
    void put(Address addr, const T &value) {
        std::memcpy(&mem.memory[addr], &value, sizeof(value));
    }

    Vertex read(Address addr) {
        Vertex result;
        std::memcpy(&result, &mem.memory[addr], sizeof(result));
        return result;
    }

    void SetUp() override {
        mem.host_page_size = KiB(4);
        mem.memory = Memory(new uint8_t[KiB(128)]{}, std::default_delete<uint8_t[]>());
        mem.allocator.set_maximum(32);
        ASSERT_EQ(mem.allocator.allocate_at(1, 15), 0);

        record.vertex_program = 0x1000;
        program = new (record.vertex_program.get(mem)) SceGxmVertexProgram{};
        program->program = 0x1800;
        SceGxmProgram gxp{};
        gxp.program_flags = SCE_GXM_PROGRAM_FLAG_BUFFER_STORE;
        put(program->program.address(), gxp);
        program->streams = { { 24, 0 }, { 32, 0 } };
        program->attributes = {
            { 1, 16, SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED, 4, 10 },
            { 0, 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 3, 0 },
            { 0, 12, SCE_GXM_ATTRIBUTE_FORMAT_F32, 3, 3 },
            { 1, 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4, 6 }
        };

        const float bones[][12] = {
            { 1, 0, 0, 4, 0, 1, 0, 0, 0, 0, 1, 0 },
            { 0, -1, 0, 0, 1, 0, 0, 8, 0, 0, 1, 0 }
        };
        put(matrices, bones);
        uniforms.bind_vertex_block(1, Ptr<uint8_t>(matrices), sizeof(bones));
        uniforms.bind_vertex_block(2, Ptr<uint8_t>(output), 16);

        record.vertex_streams[0] = { Ptr<const uint8_t>(vertices), sizeof(Vertex) };
        record.vertex_streams[1] = { Ptr<const uint8_t>(weights), sizeof(Blend) };
        put(vertices, Vertex{ 2, 4, 6, 1, 0, 0 });
        put(weights, Blend{ { 0.5f, 0.5f }, { 0, 1 } });
    }

    void TearDown() override {
        if (program)
            program->~SceGxmVertexProgram();
    }

    bool run(size_t count = 1, SceGxmIndexFormat format = SCE_GXM_INDEX_FORMAT_U16, uint32_t instances = 1) {
        return try_cpu_vertex_job_skin(record, uniforms, format, Ptr<void>(indices), count, instances, mem);
    }
};

TEST_F(VertexJob, IgnoresUnusedBoneIndicesAndTranslatesOnlyPositions) {
    put(weights, Blend{ { 0.5f, 0.5f, 0, 0 }, { 0, 1, ~0U, ~0U } });
    ASSERT_TRUE(run());
    EXPECT_EQ(read(output), (Vertex{ 1, 7, 6, 0.5f, 0.5f, 0 }));
}

TEST_F(VertexJob, RejectsNonSkinningWeightsWithoutWriting) {
    put(weights, Blend{});
    EXPECT_FALSE(run());
    put(weights, Blend{ { 0.4f, 0.2f }, { 0, 1 } });
    EXPECT_FALSE(run());
    EXPECT_EQ(read(output), Vertex{});
}

TEST_F(VertexJob, LooksPastUnweightedPrefix) {
    record.vertex_streams[0].size *= 2;
    record.vertex_streams[1].size *= 2;
    const uint16_t order[] = { 1, 1, 1, 1, 1, 1, 1, 1, 0 };
    put(indices, order);
    ASSERT_TRUE(run(9));
    EXPECT_EQ(read(output), (Vertex{ 1, 7, 6, 0.5f, 0.5f, 0 }));
}

TEST_F(VertexJob, SparseU32OutputCanExceedUniformUploadSize) {
    constexpr uint32_t v = 400;
    put(indices, v);
    record.vertex_streams[0].size = (v + 1) * sizeof(Vertex);
    record.vertex_streams[1].size = (v + 1) * sizeof(Blend);
    put(vertices + v * sizeof(Vertex), Vertex{ 1, 2, 3, 0, 1, 0 });
    put(weights + v * sizeof(Blend), Blend{ { 1, 0, 0, 0 }, { 0, 0, 0, 0 } });
    ASSERT_TRUE(run(1, SCE_GXM_INDEX_FORMAT_U32));
    EXPECT_EQ(read(output), Vertex{});
    EXPECT_EQ(read(output + v * sizeof(Vertex)), (Vertex{ 5, 2, 3, 0, 1, 0 }));
}

TEST_F(VertexJob, RepeatedIndicesCanSkinInPlace) {
    uniforms.output = vertices;
    ASSERT_TRUE(run(3));
    EXPECT_EQ(read(vertices), (Vertex{ 1, 7, 6, 0.5f, 0.5f, 0 }));
}

TEST_F(VertexJob, DoesNotWriteOnLateInvalidIndexOrWeight) {
    put(indices + 8 * sizeof(uint16_t), uint16_t{ 1 });
    EXPECT_FALSE(run(9));
    EXPECT_EQ(read(output), Vertex{});
    record.vertex_streams[0].size *= 2;
    record.vertex_streams[1].size *= 2;
    put(weights + sizeof(Blend), Blend{ { 1 }, { 2 } });
    EXPECT_FALSE(run(9));
    put(weights + sizeof(Blend), Blend{ { std::numeric_limits<float>::quiet_NaN() }, { 0 } });
    EXPECT_FALSE(run(9));
    EXPECT_EQ(read(output), Vertex{});
}

TEST_F(VertexJob, RejectsWrongShaderLayoutAndInstancing) {
    EXPECT_FALSE(run(0));
    EXPECT_FALSE(run(1, SCE_GXM_INDEX_FORMAT_U16, 2));
    program->streams[0].indexSource = SCE_GXM_INDEX_SOURCE_EACH_INSTANCE_16BIT;
    EXPECT_FALSE(run());
    program->streams[0].indexSource = SCE_GXM_INDEX_SOURCE_EACH_VERTEX_16BIT;
    program->attributes[0].offset = 12;
    EXPECT_FALSE(run());
    program->attributes[0].offset = 16;
    put(program->program.address(), SceGxmProgram{});
    EXPECT_FALSE(run());
    EXPECT_EQ(read(output), Vertex{});
}

TEST_F(VertexJob, RejectsUnmappedAndWrappingBuffers) {
    uniforms.output = 0x10000 - 12;
    EXPECT_FALSE(run());
    uniforms.output = 0xfffffff0;
    EXPECT_FALSE(run());
    uniforms.output = output;
    record.vertex_streams[1].size = sizeof(Blend) - 1;
    EXPECT_FALSE(run());
    EXPECT_EQ(read(output), Vertex{});
}

TEST_F(VertexJob, ConsumesUniformsOnceAndKeepsContextsSeparate) {
    uniforms.vertex_storage_allocated = uniforms.fragment_storage_allocated = true;
    DrawUniformState other;
    other.bind_vertex_block(2, Ptr<uint8_t>(output + 256), 16);
    const auto first = uniforms.consume();
    EXPECT_FALSE(uniforms.vertex_storage_allocated);
    EXPECT_FALSE(uniforms.fragment_storage_allocated);
    EXPECT_FALSE(uniforms.matrices.data);
    EXPECT_FALSE(uniforms.output);
    EXPECT_TRUE(try_cpu_vertex_job_skin(record, first, SCE_GXM_INDEX_FORMAT_U16, Ptr<void>(indices), 1, 1, mem));
    uniforms.bind_vertex_block(1, Ptr<uint8_t>(matrices), 96);
    EXPECT_FALSE(run());
    EXPECT_FALSE(try_cpu_vertex_job_skin(record, other, SCE_GXM_INDEX_FORMAT_U16, Ptr<void>(indices), 1, 1, mem));
    EXPECT_EQ(read(output + 256), Vertex{});
}

TEST_F(VertexJob, TracksOnlyOverlappingVertexConsumers) {
    const GXMStreamInfo produced[] = { { Ptr<const uint8_t>(output), 48 } };
    EXPECT_FALSE(reads_skinned_stream(record, produced));
    record.vertex_streams[2] = { Ptr<const uint8_t>(output + 24), 24 };
    EXPECT_TRUE(reads_skinned_stream(record, produced));
    EXPECT_FALSE(reads_skinned_stream(record, {}));
    record.vertex_streams[2].data = output + 48;
    EXPECT_FALSE(reads_skinned_stream(record, produced));
}

} // namespace
} // namespace renderer::vulkan
