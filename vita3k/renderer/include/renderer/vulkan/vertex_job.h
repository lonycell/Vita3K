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

#pragma once

#include <renderer/types.h>

#include <span>
#include <utility>

namespace renderer::vulkan {

// GXM submits the uniforms used by each draw immediately before its streams.
// Consume these bindings together, even if the draw never reaches drawIndexed.
struct DrawUniformState {
    bool vertex_storage_allocated = false;
    bool fragment_storage_allocated = false;
    GXMStreamInfo matrices;
    Ptr<uint8_t> output;

    void bind_vertex_block(int block, Ptr<uint8_t> data, uint32_t size);
    DrawUniformState consume() { return std::exchange(*this, {}); }
};

bool try_cpu_vertex_job_skin(const GxmRecordState &record, const DrawUniformState &uniforms,
    SceGxmIndexFormat format, Ptr<void> indices, size_t count, uint32_t instance_count, MemState &mem);

bool reads_skinned_stream(const GxmRecordState &record, std::span<const GXMStreamInfo> outputs);

} // namespace renderer::vulkan
