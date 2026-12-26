// GodotNext: nextgeo_gpu_cull (#76, plan §7.3)
// Shared cull layouts. Offsets match RendererRD::VirtualMeshStorage
// (records) and nextgeo_fill_vgd() (DAG groups and BVH8 nodes).

struct NextGeoGroup {
	uint cluster_offset; // 0
	uint cluster_count; // 4
	uint page_id; // 8
	uint depth; // 12
	vec4 parent_lod; // 16 (center xyz, radius)
	float parent_error; // 32
	vec3 aabb_min; // 36
	vec3 aabb_max; // 48
}; // 60 B

struct NextGeoBVHNode {
	vec4 lod_sphere; // 0
	float max_parent_error; // 16
	vec3 aabb_min; // 20
	vec3 aabb_max; // 32
	uint child_count; // 44
	uint children[8]; // 48
}; // 80 B

const uint NEXTGEO_BVH_LEAF_BIT = 0x80000000u;

layout(set = 0, binding = 0, std430) buffer restrict readonly Instances {
	NextGeoInstanceRecord data[];
}
instances;
layout(set = 0, binding = 1, std430) buffer restrict readonly Meshes {
	NextGeoMeshRecord data[];
}
meshes;
layout(set = 0, binding = 2, std430) buffer restrict readonly Dag {
	uint data[];
}
dag;

struct NextGeoCullParamsData {
	mat4 view_proj;
	mat4 prev_view_proj;
	vec4 frustum[6];
	vec4 camera; // xyz, w = max pixel error
	vec4 view; // xy = viewport size, z = z_near, w = projected pixel scale including LOD bias
	uvec4 cull; // x = layer mask, y = instance count, z = list capacity, w = flags (bit 0 = occlusion, bit 1 = main view, bit 2 = ortho, bit 3 = dual_paraboloid, bit 4 = shadow_view, bit 5 = hybrid raster, bit 6 = programmable raster bins, bit 7 = tessellation #163)
	vec4 raster_forward; // #162: camera forward axis (xyz), w = z_near of the triangle-size switch
	vec4 raster_params; // #162/#163: x = T px, y = px scale, z = 1 for an orthographic view, w = tessellation dicing rate px
	uvec4 raster_bin_demote_mask; // #153/#164: xy = pixel-programmable bins (1..64) demotable past programmable_raster_distance; zw = vertex-offset bins (1..64) demotable past vertex_offset_disable_distance
	uvec4 raster_bin_tess_mask; // #163/#165: xy = tessellated displaced bins (1..64); z = floatBitsToUint(brick_limit_at_unit_depth); w = voxel_brick_capacity
};

struct NextGeoCountersData {
	uint phase1_count;
	uint phase2_count;
	uint overflow;
	uint cluster_count;
	uint cut_lo;
	uint cut_hi;
	uint group_count;
	uint level_counts[8];
	uint cut_hash[2];
	uint pad[2];
	uint phase1_clusters;
	uint phase2_clusters;
	uint phase2_visible_count;
	uint phase2_group_count;
	uint phase2_level_counts[8];
	uint raster_sw[2]; // #162: software clusters per phase
	uint raster_hw[2]; // #162: hardware clusters per phase
	uint raster_sw_writes; // #162: samples the software rasterizer wrote (debug stats only)
	uint raster_bin_sw[2]; // #155: software clusters of programmable bins per phase
	uint raster_bin_hw[2]; // #155: hardware clusters of programmable bins per phase
	uint raster_distance_fixed[2]; // #153: pixel-programmable clusters demoted to FIXED past programmable_raster_distance
	uint vertex_offset_distance_fixed[2]; // #164: WPO clusters demoted to FIXED past vertex_offset_disable_distance
	uint vertex_offset_clamped; // #164: vertices clamped to Material.vertex_offset_max
	uint sink; // #277: D3D12 GBV atomic return sink
	uint voxel_bricks[2]; // #165: visible sparse 4^3 voxel bricks emitted per phase
};

#ifdef SHADOW_VIEW
layout(set = 0, binding = 3, std430) buffer restrict readonly ShadowCullParams {
	NextGeoCullParamsData data[];
}
shadow_culls;
#else
layout(set = 0, binding = 3, std430) buffer restrict readonly CullParams {
	mat4 view_proj;
	mat4 prev_view_proj;
	vec4 frustum[6];
	vec4 camera; // xyz, w = max pixel error
	vec4 view; // xy = viewport size, z = z_near, w = projected pixel scale including LOD bias
	uvec4 cull; // x = layer mask, y = instance count, z = list capacity, w = flags (bit 0 = occlusion, bit 1 = main view, bit 2 = ortho, bit 3 = dual_paraboloid, bit 4 = shadow_view, bit 5 = hybrid raster, bit 6 = programmable raster bins, bit 7 = tessellation #163, bit 8 = voxels #165)
	vec4 raster_forward; // #162: camera forward axis (xyz), w = z_near of the triangle-size switch
	vec4 raster_params; // #162/#163: x = T px, y = px scale, z = 1 for an orthographic view, w = tessellation dicing rate px
	uvec4 raster_bin_demote_mask; // #153/#164: xy = pixel-programmable bins (1..64) demotable past programmable_raster_distance; zw = vertex-offset bins (1..64) demotable past vertex_offset_disable_distance
	uvec4 raster_bin_tess_mask; // #163/#165: xy = tessellated displaced bins (1..64); z = floatBitsToUint(brick_limit_at_unit_depth); w = voxel_brick_capacity
}
cull;
#endif

layout(set = 0, binding = 4, std430) buffer restrict readonly Residency {
	uint data[];
}
residency;

#ifdef SHADOW_VIEW
layout(set = 0, binding = 5, std430) buffer restrict ShadowCounters {
	NextGeoCountersData data[];
}
shadow_counters;
#else
layout(set = 0, binding = 5, std430) buffer restrict Counters {
	uint phase1_count;
	uint phase2_count;
	uint overflow;
	uint cluster_count;
	uint cut_lo;
	uint cut_hi;
	uint group_count;
	uint level_counts[8];
	uint cut_hash[2];
	uint pad[2];
	uint phase1_clusters;
	uint phase2_clusters;
	uint phase2_visible_count;
	uint phase2_group_count;
	uint phase2_level_counts[8];
	uint raster_sw[2]; // #162: software clusters per phase
	uint raster_hw[2]; // #162: hardware clusters per phase
	uint raster_sw_writes; // #162: samples the software rasterizer wrote (debug stats only)
	uint raster_bin_sw[2]; // #155: software clusters of programmable bins per phase
	uint raster_bin_hw[2]; // #155: hardware clusters of programmable bins per phase
	uint raster_distance_fixed[2]; // #153: pixel-programmable clusters demoted to FIXED past programmable_raster_distance
	uint vertex_offset_distance_fixed[2]; // #164: WPO clusters demoted to FIXED past vertex_offset_disable_distance
	uint vertex_offset_clamped; // #164: vertices clamped to Material.vertex_offset_max
	uint sink; // #277: D3D12 GBV atomic return sink
	uint voxel_bricks[2]; // #165: visible sparse 4^3 voxel bricks emitted per phase
}
counters;
#endif

layout(set = 0, binding = 6, std430) buffer restrict Nodes {
	uvec2 data[];
}
nodes;

layout(set = 0, binding = 7) uniform sampler2D hiz_prev;

#ifndef SHADOW_VIEW
// Mesh-space box, placed by p_transform, against hiz_prev as seen by p_view_proj, the view that Hi-Z was
// drawn with. True only when the part of the box inside that view lies behind the farthest stored depth.
// The part outside the view is not on screen there, so it says nothing against hiding the rest.
bool nextgeo_local_aabb_hiz_occluded(vec4 p_transform[3], vec3 p_lmin, vec3 p_lmax, mat4 p_view_proj) {
	if ((cull.cull.w & 1u) == 0u || any(greaterThan(p_lmin, p_lmax))) {
		return false; // Occlusion off (the CPU parity reference), or an empty box.
	}
	vec2 uv_min = vec2(1e20);
	vec2 uv_max = vec2(-1e20);
	float nearest_depth = 0.0;
	for (int c = 0; c < 8; c++) {
		vec4 lp = vec4((c & 1) != 0 ? p_lmax.x : p_lmin.x, (c & 2) != 0 ? p_lmax.y : p_lmin.y, (c & 4) != 0 ? p_lmax.z : p_lmin.z, 1.0);
		vec4 clip = p_view_proj * vec4(dot(p_transform[0], lp), dot(p_transform[1], lp), dot(p_transform[2], lp), 1.0);
		if (clip.w <= 0.0 || clip.z >= clip.w) {
			return false; // The box reaches the eye or near plane, so its projection is not bounded by its corners.
		}
		vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
		uv_min = min(uv_min, uv);
		uv_max = max(uv_max, uv);
		nearest_depth = max(nearest_depth, clip.z / clip.w);
	}
	if (any(lessThanEqual(uv_max, vec2(0.0))) || any(greaterThanEqual(uv_min, vec2(1.0)))) {
		return false; // Fully outside that view: nothing stored covers it.
	}
	uv_min = max(uv_min, vec2(0.0));
	uv_max = min(uv_max, vec2(1.0));
	// Level 0 is half the internal resolution. At ceil(log2) the box spans at most one texel, so the four corner
	// taps read every texel it overlaps.
	vec2 sz = (uv_max - uv_min) * cull.view.xy * 0.5;
	float mip = ceil(log2(max(max(sz.x, sz.y), 1.0)));
	float occ = 1.0;
	for (int tap = 0; tap < 4; tap++) {
		vec2 uv = vec2((tap & 1) != 0 ? uv_max.x : uv_min.x, (tap & 2) != 0 ? uv_max.y : uv_min.y);
		occ = min(occ, textureLod(hiz_prev, uv, mip).r);
	}
	return nearest_depth * (1.0 + 1e-5) < occ; // A surface on the box's own face must not hide the box through rounding.
}
#endif
