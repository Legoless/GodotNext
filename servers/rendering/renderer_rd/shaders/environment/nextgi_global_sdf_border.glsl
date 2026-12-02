#[compute]
#version 460
#VERSION_DEFINES
#define EXPLICIT_FP16

// GodotNext: #329. Build the 1-voxel-bordered combined 3D brick atlas (10^3 R16F per slot)
// from static_pool and dynamic_pool for single-tap hardware trilinear sampling in swrt_sample()
// and df_sample(). Border texels copy min(static, dynamic) from the adjacent brick when resident,
// or fill max(clamped_interior, 0.0) + voxel_size when missing/unallocated so empty space never
// pulls a surface closer.

layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
#include "../half_inc.glsl"

layout(set = 0, binding = 0) uniform sampler3D static_pool;
layout(set = 0, binding = 1) uniform sampler3D dynamic_pool;
layout(set = 0, binding = 2, std430) readonly buffer PageTable {
	int data[];
}
page_table;
layout(set = 0, binding = 3, std430) readonly buffer Work {
	uint data[];
}
work;
layout(r16f, set = 0, binding = 4) uniform restrict writeonly image3D combined_pool;

layout(push_constant, std430) uniform Params {
	float voxel_size;
	uint has_dynamic;
	uint work_count;
	uint pool_capacity;
}
params;

ivec3 atlas_origin(uint slot) {
	return ivec3(
			int((slot & 31u) << 3u),
			int(((slot >> 5u) & 31u) << 3u),
			int((slot >> 10u) << 3u));
}

ivec3 combined_origin(uint slot) {
	return ivec3(
			int((slot & 31u) * 10u),
			int(((slot >> 5u) & 31u) * 10u),
			int((slot >> 10u) * 10u));
}

float fetch_combined(uint slot, ivec3 local) {
	ivec3 coord = atlas_origin(slot) + local;
	float s = texelFetch(static_pool, coord, 0).r;
	return params.has_dynamic != 0u ? min(s, texelFetch(dynamic_pool, coord, 0).r) : s;
}

void main() {
	uint work_idx = gl_WorkGroupID.x;
	if (work_idx >= params.work_count) {
		return;
	}
	uint brick_idx = work.data[work_idx];
	int slot = page_table.data[brick_idx];
	if (slot < 0 || uint(slot) >= params.pool_capacity) {
		return;
	}
	ivec3 brick = ivec3(int(brick_idx & 15u), int((brick_idx >> 4u) & 15u), int(brick_idx >> 8u));
	ivec3 dst_origin = combined_origin(uint(slot));

	for (uint idx = gl_LocalInvocationID.x; idx < 1000u; idx += 256u) {
		uint tx = idx % 10u;
		uint ty = (idx / 10u) % 10u;
		uint tz = idx / 100u;
		ivec3 local = ivec3(int(tx), int(ty), int(tz)) - ivec3(1);
		float value = 65504.0;
		if (all(greaterThanEqual(local, ivec3(0))) && all(lessThan(local, ivec3(8)))) {
			value = fetch_combined(uint(slot), local);
		} else {
			ivec3 gv = brick * 8 + local;
			bool have = false;
			if (all(greaterThanEqual(gv, ivec3(0))) && all(lessThan(gv, ivec3(128)))) {
				ivec3 nb = gv >> 3;
				int nslot = page_table.data[uint(nb.x + 16 * (nb.y + 16 * nb.z))];
				if (nslot >= 0 && uint(nslot) < params.pool_capacity) {
					float nv = fetch_combined(uint(nslot), gv & ivec3(7));
					if (nv < 60000.0) {
						value = nv;
						have = true;
					}
				}
			}
			if (!have) {
				float iv = fetch_combined(uint(slot), clamp(local, ivec3(0), ivec3(7)));
				if (iv < 60000.0) {
					value = min(max(iv, 0.0) + params.voxel_size, 59000.0);
				} else {
					value = 65504.0;
				}
			}
		}
		imageStore(combined_pool, dst_origin + ivec3(int(tx), int(ty), int(tz)), vec4(float(float16_t(value)), 0.0, 0.0, 0.0));
	}
}
