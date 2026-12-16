// GodotNext: D13 geometry arena. All triangle consumers use the same chunk
// selection and bounds, including the bind-pose and reference paths.
#ifndef NEXTGI_ARENA_INC_GLSL
#define NEXTGI_ARENA_INC_GLSL

// One complete 256 MiB chunk per storage buffer (NEXTGI_RT_CHUNK_SIZE).
#ifndef NEXTGI_ARENA_CHUNK_BYTES
#define NEXTGI_ARENA_CHUNK_BYTES (256u * 1024u * 1024u)
#endif

#ifdef NEXTGI_ARENA_TABLE
#ifndef NEXTGI_ARENA_TABLE_SET
#define NEXTGI_ARENA_TABLE_SET 1
#endif
// Slot zero holds the chunk count. Slot one is chunk four. A single
// invocation may hit a different chunk from every other lane in the wave.
layout(set = NEXTGI_ARENA_TABLE_SET, binding = 0, std430) restrict readonly buffer NextGIArenaChunk {
	uint data[];
}
nextgi_arena_table[];
#endif

bool nextgi_arena_has_chunk(uint chunk) {
#ifdef NEXTGI_ARENA_TABLE
	return chunk < nextgi_arena_table[0].data[0];
#else
	return chunk < 4u;
#endif
}

uint nextgi_arena_uint(uint chunk, uint byte_offset) {
	uint word = byte_offset >> 2u;
	if (chunk == 0u) {
		return chunk0.data[word];
	}
	if (chunk == 1u) {
		return chunk1.data[word];
	}
	if (chunk == 2u) {
		return chunk2.data[word];
	}
	if (chunk == 3u) {
		return chunk3.data[word];
	}
#ifdef NEXTGI_ARENA_TABLE
	return nextgi_arena_table[nonuniformEXT(chunk - 3u)].data[word];
#else
	return 0u;
#endif
}

vec3 nextgi_arena_position(uint chunk, uint byte_offset) {
	return uintBitsToFloat(uvec3(nextgi_arena_uint(chunk, byte_offset), nextgi_arena_uint(chunk, byte_offset + 4u), nextgi_arena_uint(chunk, byte_offset + 8u)));
}

// Test element numbers before multiplying. A bad index must not wrap a
// 32-bit byte offset into an apparently valid address in another surface.
bool nextgi_arena_indices(uint chunk, uint base, uint primitive, out uvec3 indices) {
	const uint last_start = NEXTGI_ARENA_CHUNK_BYTES - 12u;
	if (!nextgi_arena_has_chunk(chunk) || base > last_start || primitive > (last_start - base) / 12u) {
		return false;
	}
	uint index_byte = base + primitive * 12u;
	indices = uvec3(nextgi_arena_uint(chunk, index_byte), nextgi_arena_uint(chunk, index_byte + 4u), nextgi_arena_uint(chunk, index_byte + 8u));
	return true;
}

bool nextgi_arena_has_attributes(uint chunk, uint base, uvec3 indices) {
	// #130: 32-byte range header, then 20 bytes per vertex.
	const uint last_start = NEXTGI_ARENA_CHUNK_BYTES - 32u - 20u;
	return nextgi_arena_has_chunk(chunk) && base <= last_start && max(max(indices.x, indices.y), indices.z) <= (last_start - base) / 20u;
}

// Inline and pipeline shadow rays use the same UVs as the material hit.
// Index and attribute streams may occupy different arena chunks.
bool nextgi_arena_shadow_uv(uvec2 index_stream, uvec2 attribute_stream, uint primitive, vec2 bary, out vec2 uv) {
	uint chunk = attribute_stream.x;
	uint base = attribute_stream.y;
	uvec3 indices;
	if (!nextgi_arena_indices(index_stream.x, index_stream.y, primitive, indices) || !nextgi_arena_has_attributes(chunk, base, indices)) {
		return false;
	}
	vec2 uv_min = uintBitsToFloat(uvec2(nextgi_arena_uint(chunk, base), nextgi_arena_uint(chunk, base + 4u)));
	vec2 uv_extent = uintBitsToFloat(uvec2(nextgi_arena_uint(chunk, base + 8u), nextgi_arena_uint(chunk, base + 12u)));
	vec2 a = uv_min + unpackUnorm2x16(nextgi_arena_uint(chunk, base + 40u + indices.x * 20u)) * uv_extent;
	vec2 b = uv_min + unpackUnorm2x16(nextgi_arena_uint(chunk, base + 40u + indices.y * 20u)) * uv_extent;
	vec2 c = uv_min + unpackUnorm2x16(nextgi_arena_uint(chunk, base + 40u + indices.z * 20u)) * uv_extent;
	uv = a * (1.0 - bary.x - bary.y) + b * bary.x + c * bary.y;
	return true;
}

bool nextgi_arena_triangle(uint chunk, NextGISurfaceRecord surface, uint primitive, uint vertex_base, out vec3 p0, out vec3 p1, out vec3 p2, out uvec3 indices) {
	const uint last_start = NEXTGI_ARENA_CHUNK_BYTES - 12u;
	if (primitive >= surface.triangle_count || vertex_base > last_start || !nextgi_arena_indices(chunk, surface.index_offset, primitive, indices)) {
		return false;
	}
	// Stage-2 cards read a packed uint16 group for this same triangle.
	if ((surface.flags & 2u) != 0u && (surface.flags & ~15u) > NEXTGI_ARENA_CHUNK_BYTES - (primitive + 1u) * 2u) {
		return false;
	}

	if (max(max(indices.x, indices.y), indices.z) > (last_start - vertex_base) / 12u) {
		return false;
	}
	p0 = nextgi_arena_position(chunk, vertex_base + indices.x * 12u);
	p1 = nextgi_arena_position(chunk, vertex_base + indices.y * 12u);
	p2 = nextgi_arena_position(chunk, vertex_base + indices.z * 12u);
	return true;
}

bool nextgi_arena_triangle(uint chunk, NextGISurfaceRecord surface, uint primitive, uint vertex_base, out vec3 p0, out vec3 p1, out vec3 p2) {
	uvec3 indices;
	return nextgi_arena_triangle(chunk, surface, primitive, vertex_base, p0, p1, p2, indices);
}

#endif // NEXTGI_ARENA_INC_GLSL
