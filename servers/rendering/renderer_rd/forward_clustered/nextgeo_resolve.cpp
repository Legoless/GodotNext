/**************************************************************************/
/*  nextgeo_resolve.cpp                                                   */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "nextgeo_resolve.h"

#include "core/object/callable_mp.h"
#include "core/os/mutex.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/storage/virtual_mesh_storage.h"

#include <atomic>

namespace RendererSceneRenderImplementation {

namespace {

constexpr uint32_t CLASSIFY_FLAG_WRITE_BUCKET_IMG = 1u << 0u;
constexpr uint32_t CLASSIFY_FLAG_COLLECT_STATS = 1u << 1u;
constexpr uint32_t BINNING_FLAG_USE_BUCKET_TEX = 1u << 0u;

struct ClassifyPush {
	uint32_t viewport_width = 0;
	uint32_t viewport_height = 0;
	uint32_t bucket_count = 0;
	uint32_t max_tiles = 0;
	uint32_t flags = 0;
	uint32_t pad0 = 0;
	uint32_t pad1 = 0;
	uint32_t pad2 = 0;
};

static_assert(sizeof(ClassifyPush) == 32);
static_assert(sizeof(NextGeoResolve::ResolvePush) == 32);
static_assert(sizeof(NextGeoResolve::GBufferLightingPush) == 32);
static_assert(sizeof(NextGeoResolve::ClassifyStats) == 16);

struct MaterialDepthPush {
	uint32_t bucket_count = 0;
	uint32_t use_d16 = 0;
	uint32_t pad0 = 0;
	uint32_t pad1 = 0;
};

static_assert(sizeof(MaterialDepthPush) == 16);

// GodotNext: nextgeo_shading_bins (#158), nextgeo_resolve (#321). shading_binning.glsl's PushParams.
struct BinningPush {
	uint32_t viewport_width = 0;
	uint32_t viewport_height = 0;
	uint32_t bin_count = 0;
	uint32_t pixel_capacity = 0;
	uint32_t region_min[2] = { 0, 0 };
	uint32_t region_max[2] = { 0, 0 };
	uint32_t flags = 0;
	uint32_t pad0 = 0;
	uint32_t pad1 = 0;
	uint32_t pad2 = 0;
};

static_assert(sizeof(BinningPush) == 48);

enum BinningPass {
	BINNING_CLEAR,
	BINNING_COUNT,
	BINNING_PREFIX,
	BINNING_SCATTER,
	BINNING_PASS_MAX,
};

std::atomic<uint32_t> s_last_published_bucket_count{ 0 };
std::atomic<uint32_t> s_last_published_stage_a_draws{ 0 };
std::atomic<uint32_t> s_last_published_stage_b_draws{ 0 };
// GodotNext: nextgeo_shading_bins (#158). Buckets each stage shaded through compute bins.
std::atomic<uint32_t> s_last_published_stage_a_compute{ 0 };
std::atomic<uint32_t> s_last_published_stage_b_compute{ 0 };
// GodotNext: nextgeo_gbuffer_resolve (#322). Single material-free Stage B lighting pass count (0 or 1).
std::atomic<uint32_t> s_last_published_stage_b_gbuffer_dispatches{ 0 };
// GodotNext: nextgeo_resolve (#321). Last async readback of classify tile counters.
std::atomic<uint32_t> s_last_published_mixed_tiles{ 0 };
std::atomic<uint32_t> s_last_published_tile_bucket_pairs{ 0 };
std::atomic<uint32_t> s_last_published_active_tiles{ 0 };
Mutex s_stats_registry_mutex;
uint64_t s_stats_next_token = 1;
HashMap<uint64_t, NextGeoResolve *> s_stats_registry;

uint32_t round_up_pow2(uint32_t p_value, uint32_t p_min) {
	uint32_t v = MAX(p_value, p_min);
	v--;
	v |= v >> 1u;
	v |= v >> 2u;
	v |= v >> 4u;
	v |= v >> 8u;
	v |= v >> 16u;
	v++;
	return v;
}

} // namespace

uint32_t NextGeoResolve::get_last_published_bucket_count() {
	return s_last_published_bucket_count.load(std::memory_order_relaxed);
}

uint32_t NextGeoResolve::get_last_published_stage_a_draws() {
	return s_last_published_stage_a_draws.load(std::memory_order_relaxed);
}

uint32_t NextGeoResolve::get_last_published_stage_b_draws() {
	return s_last_published_stage_b_draws.load(std::memory_order_relaxed);
}

// GodotNext: nextgeo_shading_bins (#158)
uint32_t NextGeoResolve::get_last_published_stage_a_compute() {
	return s_last_published_stage_a_compute.load(std::memory_order_relaxed);
}

uint32_t NextGeoResolve::get_last_published_stage_b_compute() {
	return s_last_published_stage_b_compute.load(std::memory_order_relaxed);
}

// GodotNext: nextgeo_gbuffer_resolve (#322)
uint32_t NextGeoResolve::get_last_published_stage_b_gbuffer_dispatches() {
	return s_last_published_stage_b_gbuffer_dispatches.load(std::memory_order_relaxed);
}

RendererRD::NextGeoGBufferReason NextGeoResolve::get_bucket_gbuffer_reason(uint32_t p_bucket, bool p_gbuffer_enabled) const {
	if (!p_gbuffer_enabled) {
		return RendererRD::NEXTGEO_GBUFFER_REASON_SETTING;
	}
	if (p_bucket >= buckets.size() || buckets[p_bucket].shader == nullptr) {
		return RendererRD::NEXTGEO_GBUFFER_REASON_SETTING;
	}
	return buckets[p_bucket].shader->get_nextgeo_gbuffer_reason();
}

uint32_t NextGeoResolve::get_gbuffer_bucket_count() const {
	uint32_t count = 0;
	for (uint32_t i = 0; i < buckets.size(); i++) {
		if (is_bucket_gbuffer_eligible(i)) {
			count++;
		}
	}
	return count;
}

// GodotNext: nextgeo_resolve (#321)
RD::DataFormat NextGeoResolve::choose_material_depth_format(uint32_t p_bucket_count, bool p_d16_supported, bool p_d32_supported) {
	if (p_bucket_count == 0u) {
		return RD::DATA_FORMAT_MAX;
	}
	if (p_bucket_count <= MATERIAL_DEPTH_D16_MAX_BUCKETS && p_d16_supported) {
		return RD::DATA_FORMAT_D16_UNORM;
	}
	if (p_bucket_count <= MATERIAL_DEPTH_D32_MAX_BUCKETS && p_d32_supported) {
		return RD::DATA_FORMAT_D32_SFLOAT;
	}
	return RD::DATA_FORMAT_MAX;
}

NextGeoResolve::ClassifyStats NextGeoResolve::get_last_published_classify_stats() {
	ClassifyStats out;
	out.mixed_tiles = s_last_published_mixed_tiles.load(std::memory_order_relaxed);
	out.tile_bucket_pairs = s_last_published_tile_bucket_pairs.load(std::memory_order_relaxed);
	out.active_tiles = s_last_published_active_tiles.load(std::memory_order_relaxed);
	return out;
}

void NextGeoResolve::_readback_classify_stats_static(const PackedByteArray &p_data, uint64_t p_token, uint32_t p_ring_slot) {
	NextGeoResolve *resolve = nullptr;
	{
		MutexLock lock(s_stats_registry_mutex);
		NextGeoResolve **found = s_stats_registry.getptr(p_token);
		if (found != nullptr) {
			resolve = *found;
			s_stats_registry.erase(p_token);
		}
	}
	if (resolve != nullptr) {
		resolve->pending_stats_tokens.erase(p_token);
		resolve->_publish_classify_stats(p_data, p_ring_slot);
	}
}

void NextGeoResolve::_publish_classify_stats(const PackedByteArray &p_data, uint32_t p_ring_slot) {
	if (p_ring_slot >= 3u) {
		return;
	}
	resolve_stats_pending[p_ring_slot] = false;
	if (p_data.size() < int(sizeof(ClassifyStats))) {
		return;
	}
	ClassifyStats stats;
	memcpy(&stats, p_data.ptr(), sizeof(ClassifyStats));
	s_last_published_mixed_tiles.store(stats.mixed_tiles, std::memory_order_relaxed);
	s_last_published_tile_bucket_pairs.store(stats.tile_bucket_pairs, std::memory_order_relaxed);
	s_last_published_active_tiles.store(stats.active_tiles, std::memory_order_relaxed);
}

uint32_t NextGeoResolve::get_compute_bucket_count() const {
	uint32_t count = 0;
	for (uint32_t i = 0; i < buckets.size(); i++) {
		if (is_bucket_compute(i)) {
			count++;
		}
	}
	return count;
}

// GodotNext: nextgeo_vertex_offset (#164).
bool NextGeoResolve::has_vertex_offset_buckets() const {
	for (uint32_t i = 0; i < buckets.size(); i++) {
		if (buckets[i].shader != nullptr && buckets[i].shader->uses_vertex) {
			return true;
		}
	}
	return false;
}

bool NextGeoResolve::compute_target_storable(RID p_texture, RD::DataFormat p_format) {
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr || p_texture.is_null() || !rd->texture_is_valid(p_texture)) {
		return false;
	}
	const RD::TextureFormat tf = rd->texture_get_format(p_texture);
	return tf.format == p_format && tf.samples == RD::TEXTURE_SAMPLES_1 && tf.texture_type == RD::TEXTURE_TYPE_2D && (tf.usage_bits & RD::TEXTURE_USAGE_STORAGE_BIT) != 0 &&
			rd->texture_is_format_supported_for_usage(p_format, RD::TEXTURE_USAGE_STORAGE_BIT);
}

void NextGeoResolve::begin_frame() {
	buckets.clear();
	bucket_map.clear();
	current_max_tiles = 0;
	binned = false; // GodotNext: nextgeo_shading_bins (#158)
	material_bucket_written = false; // GodotNext: nextgeo_resolve (#321)
	diced_patches_buffer = RID(); // GodotNext: nextgeo_tessellation (#163)
	voxel_bricks_buffer = RID(); // GodotNext: nextgeo_voxels (#165)
}

uint32_t NextGeoResolve::register_bucket(SceneShaderForwardClustered::MaterialData *p_material, SceneShaderForwardClustered::ShaderData *p_shader, RID p_material_uniform_set, uint32_t p_material_feedback_index, SceneShaderForwardClustered::ShaderSpecialization p_specialization) {
	if (p_material == nullptr || p_shader == nullptr) {
		return BUCKET_INVALID;
	}
	MaterialBucketKey key;
	key.material = p_material;
	key.shader = p_shader;
	key.material_uniform_set = p_material_uniform_set;
	key.spec_packed_0 = p_specialization.packed_0;
	key.spec_packed_1 = p_specialization.packed_1;

	const uint32_t *existing = bucket_map.getptr(key);
	if (existing != nullptr) {
		if (buckets[*existing].material_feedback_index == UINT32_MAX && p_material_feedback_index != UINT32_MAX) {
			buckets[*existing].material_feedback_index = p_material_feedback_index;
		}
		return *existing;
	}

	if (buckets.size() >= BUCKET_INVALID) {
		return BUCKET_INVALID;
	}

	const uint32_t slot = buckets.size();
	MaterialBucket bucket;
	bucket.material = p_material;
	bucket.shader = p_shader;
	bucket.material_uniform_set = p_material_uniform_set;
	bucket.material_feedback_index = p_material_feedback_index;
	bucket.specialization = p_specialization;
	buckets.push_back(bucket);
	bucket_map[key] = slot;
	return slot;
}

bool NextGeoResolve::_ensure() {
	if (initialized) {
		return true;
	}
	if (failed) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr) {
		return false;
	}

#ifdef REAL_T_IS_DOUBLE
	const String base_defines = "\n#define REAL_T_IS_DOUBLE\n";
#else
	const String base_defines = "";
#endif
	// GodotNext: nextgeo_resolve (#323, #321). Use subgroup ballots/votes in mixed-tile classify when supported.
	const uint32_t req_subgroup_ops = RD::SUBGROUP_BASIC_BIT | RD::SUBGROUP_BALLOT_BIT | RD::SUBGROUP_VOTE_BIT;
	const bool use_subgroup_ballot = (rd->limit_get(RD::LIMIT_SUBGROUP_IN_SHADERS) & RD::SHADER_STAGE_COMPUTE_BIT) != 0 &&
			(rd->limit_get(RD::LIMIT_SUBGROUP_OPERATIONS) & req_subgroup_ops) == req_subgroup_ops;
	const String classify_defines = use_subgroup_ballot ? (base_defines + "\n#define NEXTGEO_USE_SUBGROUP_BALLOT\n") : base_defines;
	classify_shader.initialize(Vector<String>({
			base_defines + "\n#define INIT_INDIRECT\n",
			classify_defines,
	}));
	classify_version = classify_shader.version_create();
	if (!classify_version.is_valid()) {
		failed = true;
		return false;
	}
	init_indirect_pipeline = rd->compute_pipeline_create(classify_shader.version_get_shader(classify_version, 0));
	classify_pipeline = rd->compute_pipeline_create(classify_shader.version_get_shader(classify_version, 1));
	if (!init_indirect_pipeline.is_valid() || !classify_pipeline.is_valid()) {
		failed = true;
		return false;
	}

	Vector<uint8_t> zero_buf;
	zero_buf.resize(256);
	zero_buf.fill(0);
	dummy_buffer = rd->storage_buffer_create(256, zero_buf);
	// GodotNext: nextgeo_resolve (#321). Per-frame classify tile counters.
	Vector<uint8_t> stats_zero;
	stats_zero.resize(sizeof(ClassifyStats));
	stats_zero.fill(0);
	resolve_stats_buffer = rd->storage_buffer_create(sizeof(ClassifyStats), stats_zero);

	RD::TextureFormat tf;
	tf.format = RD::DATA_FORMAT_R32_UINT;
	tf.width = 1;
	tf.height = 1;
	tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
	Vector<uint8_t> vis_fill;
	vis_fill.resize(4);
	const uint32_t invalid_vis = 0xFFFFFFFFu;
	memcpy(vis_fill.ptrw(), &invalid_vis, sizeof(uint32_t));
	Vector<Vector<uint8_t>> tex_data;
	tex_data.push_back(vis_fill);
	dummy_vis_tex = rd->texture_create(tf, RD::TextureView(), tex_data);

	if (rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R32_UINT, RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT)) {
		RD::TextureFormat btf = tf;
		btf.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
		dummy_bucket_tex = rd->texture_create(btf, RD::TextureView(), tex_data);
	}

	initialized = dummy_buffer.is_valid() && dummy_vis_tex.is_valid() && resolve_stats_buffer.is_valid();
	if (!initialized) {
		failed = true;
	}
	return initialized;
}

void NextGeoResolve::_ensure_classify_buffers(uint32_t p_bucket_count, uint32_t p_max_tiles) {
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr) {
		return;
	}
	const uint32_t wanted_buckets = round_up_pow2(p_bucket_count, 16u);
	if (!indirect_args_buffer.is_valid() || wanted_buckets > indirect_bucket_capacity) {
		if (indirect_args_buffer.is_valid()) {
			rd->free_rid(indirect_args_buffer);
		}
		indirect_bucket_capacity = wanted_buckets;
		indirect_args_buffer = rd->storage_buffer_create(indirect_bucket_capacity * 16u, Vector<uint8_t>(), RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
	}

	const uint64_t wanted_words_64 = uint64_t(wanted_buckets) * uint64_t(MAX(p_max_tiles, 1u));
	const uint32_t wanted_words = round_up_pow2(uint32_t(MIN<uint64_t>(wanted_words_64, 0x3FFFFFFFull)), 256u);
	if (!tile_list_buffer.is_valid() || wanted_words > tile_list_word_capacity) {
		if (tile_list_buffer.is_valid()) {
			rd->free_rid(tile_list_buffer);
		}
		tile_list_word_capacity = wanted_words;
		tile_list_buffer = rd->storage_buffer_create(tile_list_word_capacity * sizeof(uint32_t));
	}
}

RID NextGeoResolve::get_instance_data_buffer() {
	if (!_ensure()) {
		return RID();
	}
	return instance_data_buffer.is_valid() ? instance_data_buffer : dummy_buffer;
}

RID NextGeoResolve::get_bucket_table_buffer() {
	if (!_ensure()) {
		return RID();
	}
	return bucket_table_buffer.is_valid() ? bucket_table_buffer : dummy_buffer;
}

bool NextGeoResolve::upload_tables(const uint32_t *p_bucket_table, uint32_t p_bucket_table_words, const void *p_instance_data, uint32_t p_instance_data_bytes) {
	if (!_ensure()) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	const uint32_t bucket_bytes = p_bucket_table_words * sizeof(uint32_t);
	if (bucket_bytes > 0 && p_bucket_table != nullptr) {
		const uint32_t wanted = round_up_pow2(bucket_bytes, 256u);
		if (!bucket_table_buffer.is_valid() || wanted > bucket_table_byte_capacity) {
			if (bucket_table_buffer.is_valid()) {
				rd->free_rid(bucket_table_buffer);
			}
			bucket_table_byte_capacity = wanted;
			bucket_table_buffer = rd->storage_buffer_create(bucket_table_byte_capacity);
		}
		if (bucket_table_buffer.is_valid()) {
			rd->buffer_update(bucket_table_buffer, 0, bucket_bytes, p_bucket_table);
		}
	}

	if (p_instance_data_bytes > 0 && p_instance_data != nullptr) {
		const uint32_t wanted = round_up_pow2(p_instance_data_bytes, 256u);
		if (!instance_data_buffer.is_valid() || wanted > instance_data_byte_capacity) {
			if (instance_data_buffer.is_valid()) {
				rd->free_rid(instance_data_buffer);
			}
			instance_data_byte_capacity = wanted;
			instance_data_buffer = rd->storage_buffer_create(instance_data_byte_capacity);
		}
		if (instance_data_buffer.is_valid()) {
			rd->buffer_update(instance_data_buffer, 0, p_instance_data_bytes, p_instance_data);
		}
	}

	return true;
}

bool NextGeoResolve::classify(RendererVirtualMeshStorage *p_storage, RID p_visibility_tex, RID p_visible_clusters_buf, const Size2i &p_viewport_size, RID p_material_bucket_tex, bool p_collect_stats) {
	s_last_published_bucket_count.store(buckets.size(), std::memory_order_relaxed);
	s_last_published_stage_a_draws.store(0, std::memory_order_relaxed);
	s_last_published_stage_b_draws.store(0, std::memory_order_relaxed);
	// GodotNext: nextgeo_shading_bins (#158)
	s_last_published_stage_a_compute.store(0, std::memory_order_relaxed);
	s_last_published_stage_b_compute.store(0, std::memory_order_relaxed);
	// GodotNext: nextgeo_gbuffer_resolve (#322)
	s_last_published_stage_b_gbuffer_dispatches.store(0, std::memory_order_relaxed);
	binned = false;
	material_bucket_written = false;

	if (buckets.is_empty() || p_storage == nullptr || !p_visibility_tex.is_valid() || !p_visible_clusters_buf.is_valid()) {
		return false;
	}
	if (!_ensure()) {
		return false;
	}

	RenderingDevice *rd = RD::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	if (rd == nullptr || uniform_set_cache == nullptr) {
		return false;
	}

	const uint32_t width = uint32_t(MAX(p_viewport_size.x, 1));
	const uint32_t height = uint32_t(MAX(p_viewport_size.y, 1));
	const uint32_t tiles_x = (width + 7u) / 8u;
	const uint32_t tiles_y = (height + 7u) / 8u;
	current_max_tiles = MAX(tiles_x * tiles_y, 1u);
	_ensure_classify_buffers(buckets.size(), current_max_tiles);
	if (!indirect_args_buffer.is_valid() || !tile_list_buffer.is_valid()) {
		return false;
	}

	const RID record_buf = p_storage->get_record_buffer().is_valid() ? p_storage->get_record_buffer() : dummy_buffer;
	const RID mesh_buf = p_storage->get_mesh_record_buffer().is_valid() ? p_storage->get_mesh_record_buffer() : dummy_buffer;
	const RID cluster_buf = p_storage->get_cluster_buffer().is_valid() ? p_storage->get_cluster_buffer() : dummy_buffer;
	const RID bucket_buf = bucket_table_buffer.is_valid() ? bucket_table_buffer : dummy_buffer;
	const RID patches_buf = diced_patches_buffer.is_valid() ? diced_patches_buffer : dummy_buffer;
	const RID page_buf = p_storage->get_page_buffer().is_valid() ? p_storage->get_page_buffer() : dummy_buffer;
	const RID voxels_buf = voxel_bricks_buffer.is_valid() ? voxel_bricks_buffer : dummy_buffer;
	const bool write_bucket_img = p_material_bucket_tex.is_valid();
	const RID bucket_img = write_bucket_img ? p_material_bucket_tex : dummy_bucket_tex;
	if (!bucket_img.is_valid()) {
		return false;
	}

	LocalVector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 0, p_visibility_tex));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, p_visible_clusters_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, record_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, mesh_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, cluster_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, bucket_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, indirect_args_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, tile_list_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, patches_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 9, page_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 10, voxels_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 12, resolve_stats_buffer));

	RID init_set = uniform_set_cache->get_cache_vec(classify_shader.version_get_shader(classify_version, 0), 0, uniforms);
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 11, bucket_img));
	RID classify_set = uniform_set_cache->get_cache_vec(classify_shader.version_get_shader(classify_version, 1), 0, uniforms);

	ClassifyPush push;
	push.viewport_width = width;
	push.viewport_height = height;
	push.bucket_count = buckets.size();
	push.max_tiles = current_max_tiles;
	push.flags = (write_bucket_img ? CLASSIFY_FLAG_WRITE_BUCKET_IMG : 0u) | (p_collect_stats ? CLASSIFY_FLAG_COLLECT_STATS : 0u);
	if (!init_set.is_valid() || !classify_set.is_valid()) {
		return false;
	}
	RD::ComputeListID cl = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(cl, init_indirect_pipeline);
	rd->compute_list_bind_uniform_set(cl, init_set, 0);
	rd->compute_list_set_push_constant(cl, &push, sizeof(push));
	rd->compute_list_dispatch(cl, (buckets.size() + 63u) / 64u, 1u, 1u);
	rd->compute_list_add_barrier(cl);
	rd->compute_list_bind_compute_pipeline(cl, classify_pipeline);
	rd->compute_list_bind_uniform_set(cl, classify_set, 0);
	rd->compute_list_set_push_constant(cl, &push, sizeof(push));
	rd->compute_list_dispatch(cl, tiles_x, tiles_y, 1u);
	rd->compute_list_end();

	material_bucket_written = write_bucket_img;

	// GodotNext: nextgeo_resolve (#321). Async readback of mixed-tile & (tile, bucket) pair counters when debug_stats is enabled.
	if (p_collect_stats) {
		const uint32_t slot = resolve_stats_ring_cursor % 3u;
		resolve_stats_ring_cursor++;
		if (!resolve_stats_pending[slot]) {
			if (!resolve_stats_ring[slot].is_valid()) {
				Vector<uint8_t> stats_zero;
				stats_zero.resize(sizeof(ClassifyStats));
				stats_zero.fill(0);
				resolve_stats_ring[slot] = rd->storage_buffer_create(sizeof(ClassifyStats), stats_zero);
			}
			if (resolve_stats_ring[slot].is_valid()) {
				rd->buffer_copy(resolve_stats_buffer, resolve_stats_ring[slot], 0, 0, sizeof(ClassifyStats));
				uint64_t token = 0;
				{
					MutexLock lock(s_stats_registry_mutex);
					token = s_stats_next_token++;
					s_stats_registry.insert(token, this);
				}
				pending_stats_tokens.push_back(token);
				resolve_stats_pending[slot] = true;
				if (rd->buffer_get_data_async(resolve_stats_ring[slot], callable_mp_static(&NextGeoResolve::_readback_classify_stats_static).bind(token, slot), 0, sizeof(ClassifyStats)) != OK) {
					resolve_stats_pending[slot] = false;
					pending_stats_tokens.erase(token);
					MutexLock lock(s_stats_registry_mutex);
					s_stats_registry.erase(token);
				}
			}
		}
	}

	return true;
}

bool NextGeoResolve::_ensure_material_depth_shader() {
	if (material_depth_initialized) {
		return true;
	}
	if (material_depth_failed) {
		return false;
	}
	material_depth_shader.initialize(Vector<String>({ "" }));
	material_depth_version = material_depth_shader.version_create();
	if (!material_depth_version.is_valid()) {
		material_depth_failed = true;
		return false;
	}
	material_depth_initialized = true;
	return true;
}

bool NextGeoResolve::write_material_depth(RID p_material_bucket_tex, RID p_material_depth_tex, bool p_use_d16) {
	if (buckets.is_empty() || !material_bucket_written || !p_material_bucket_tex.is_valid() || !p_material_depth_tex.is_valid()) {
		return false;
	}
	if (!_ensure_material_depth_shader()) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	FramebufferCacheRD *fb_cache = FramebufferCacheRD::get_singleton();
	if (rd == nullptr || uniform_set_cache == nullptr || fb_cache == nullptr) {
		return false;
	}

	const RID fb = fb_cache->get_cache_multiview(1, p_material_depth_tex);
	if (!fb.is_valid()) {
		return false;
	}
	const RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(fb);
	const RID shader_rid = material_depth_shader.version_get_shader(material_depth_version, 0);
	if (!shader_rid.is_valid()) {
		return false;
	}

	RID pipeline;
	if (const RID *cached = material_depth_pipelines.getptr(fb_format)) {
		pipeline = *cached;
	} else {
		RD::PipelineRasterizationState raster_state;
		raster_state.cull_mode = RD::POLYGON_CULL_DISABLED;
		RD::PipelineMultisampleState multisample_state;
		multisample_state.sample_count = rd->texture_get_format(p_material_depth_tex).samples;
		RD::PipelineDepthStencilState depth_state;
		depth_state.enable_depth_test = true;
		depth_state.enable_depth_write = true;
		depth_state.depth_compare_operator = RD::COMPARE_OP_ALWAYS;
		RD::PipelineColorBlendState blend_state;
		pipeline = rd->render_pipeline_create(
				shader_rid,
				fb_format,
				RD::INVALID_ID,
				RD::RENDER_PRIMITIVE_TRIANGLES,
				raster_state,
				multisample_state,
				depth_state,
				blend_state,
				0);
		if (!pipeline.is_valid()) {
			return false;
		}
		material_depth_pipelines.insert(fb_format, pipeline);
	}

	RD::Uniform u_bucket(RD::UNIFORM_TYPE_TEXTURE, 0, p_material_bucket_tex);
	const RID set = uniform_set_cache->get_cache(shader_rid, 0, u_bucket);
	if (!set.is_valid()) {
		return false;
	}

	MaterialDepthPush push;
	push.bucket_count = buckets.size();
	push.use_d16 = p_use_d16 ? 1u : 0u;

	RD::DrawListID dl = rd->draw_list_begin(fb, RD::DRAW_CLEAR_DEPTH, Vector<Color>(), 0.0f, 0u);
	rd->draw_list_bind_render_pipeline(dl, pipeline);
	rd->draw_list_bind_uniform_set(dl, set, 0);
	rd->draw_list_set_push_constant(dl, &push, sizeof(push));
	rd->draw_list_draw(dl, false, 1u, 3u);
	rd->draw_list_end();
	return true;
}

RID NextGeoResolve::_build_resolve_uniform_set(RID p_shader_rid, RendererVirtualMeshStorage *p_storage, RID p_visibility_tex, RID p_visible_clusters_buf) {
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	if (uniform_set_cache == nullptr || !p_shader_rid.is_valid() || p_storage == nullptr) {
		return RID();
	}

	const RID vis_tex = p_visibility_tex.is_valid() ? p_visibility_tex : dummy_vis_tex;
	const RID clusters_buf = p_visible_clusters_buf.is_valid() ? p_visible_clusters_buf : dummy_buffer;
	const RID record_buf = p_storage->get_record_buffer().is_valid() ? p_storage->get_record_buffer() : dummy_buffer;
	const RID mesh_buf = p_storage->get_mesh_record_buffer().is_valid() ? p_storage->get_mesh_record_buffer() : dummy_buffer;
	const RID cluster_buf = p_storage->get_cluster_buffer().is_valid() ? p_storage->get_cluster_buffer() : dummy_buffer;
	const RID page_buf = p_storage->get_page_buffer().is_valid() ? p_storage->get_page_buffer() : dummy_buffer;
	const RID bucket_buf = bucket_table_buffer.is_valid() ? bucket_table_buffer : dummy_buffer;
	const RID tiles_buf = tile_list_buffer.is_valid() ? tile_list_buffer : dummy_buffer;
	const RID inst_buf = instance_data_buffer.is_valid() ? instance_data_buffer : dummy_buffer;
	const RID spline_buf = p_storage->get_spline_buffer().is_valid() ? p_storage->get_spline_buffer() : dummy_buffer;
	const RID skin_palette_buf = p_storage->get_skin_palette_buffer().is_valid() ? p_storage->get_skin_palette_buffer() : dummy_buffer;
	const RID skin_inst_buf = p_storage->get_skin_instance_buffer().is_valid() ? p_storage->get_skin_instance_buffer() : dummy_buffer;
	const RID cluster_skin_buf = p_storage->get_cluster_skin_buffer().is_valid() ? p_storage->get_cluster_skin_buffer() : dummy_buffer;
	const RID patches_buf = diced_patches_buffer.is_valid() ? diced_patches_buffer : dummy_buffer;
	const RID attr_buf = p_storage->get_instance_attributes_buffer().is_valid() ? p_storage->get_instance_attributes_buffer() : dummy_buffer;
	const RID wind_params_buf = p_storage->get_wind_params_buffer().is_valid() ? p_storage->get_wind_params_buffer() : dummy_buffer;
	const RID wind_meshes_buf = p_storage->get_wind_meshes_buffer().is_valid() ? p_storage->get_wind_meshes_buffer() : dummy_buffer;
	const RID voxels_buf = voxel_bricks_buffer.is_valid() ? voxel_bricks_buffer : dummy_buffer;

	LocalVector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 0, vis_tex));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, clusters_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, record_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, mesh_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, cluster_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, page_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, bucket_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, tiles_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, inst_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 16, spline_buf));
	// GodotNext: nextgeo_skinned_runtime (#160). Bindings 17..19 match scene_forward_clustered_inc.glsl (9..15 = compute bins/velocity, 16 = splines).
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 17, skin_palette_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 18, skin_inst_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 19, cluster_skin_buf));
	// GodotNext: nextgeo_tessellation (#163). Binding 20 holds compact diced patch records.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 20, patches_buf));
	// GodotNext: nextgeo_foliage_instancing (#151). Binding 21 holds per-record INSTANCE_COLOR/CUSTOM/ID.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 21, attr_buf));
	// GodotNext: nextgeo_voxels (#165). Binding 22 holds visible sparse 4^3 voxel brick records.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 22, voxels_buf));
	// GodotNext: nextgeo_resolve (#323). Binding 23 aliases page_buf as a 16-byte aligned uvec4 view.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 23, page_buf));
	// GodotNext: nextgeo_foliage_wind (#152). Bindings 24..25 hold wind params and per-mesh wind skeletons.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 24, wind_params_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 25, wind_meshes_buf));

	return uniform_set_cache->get_cache_vec(p_shader_rid, RenderForwardClustered::TRANSFORMS_UNIFORM_SET, uniforms);
}

// GodotNext: nextgeo_gbuffer_resolve (#322, plan v3.9.27 §5 D7, §7.4).
void NextGeoResolve::_ensure_gbuffer_eligible_buffer(uint32_t p_bucket_count) {
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr) {
		return;
	}
	const uint32_t wanted = round_up_pow2(MAX(p_bucket_count, 16u), 16u);
	if (!gbuffer_bucket_eligible_buffer.is_valid() || wanted > gbuffer_bucket_eligible_capacity) {
		if (gbuffer_bucket_eligible_buffer.is_valid()) {
			rd->free_rid(gbuffer_bucket_eligible_buffer);
		}
		gbuffer_bucket_eligible_capacity = wanted;
		gbuffer_bucket_eligible_buffer = rd->storage_buffer_create(gbuffer_bucket_eligible_capacity * sizeof(uint32_t));
	}
}

RID NextGeoResolve::_build_gbuffer_lighting_uniform_set(RID p_shader_rid, RendererVirtualMeshStorage *p_storage, const GBufferTargets &p_gbuffer, const ComputeStage *p_compute) {
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	if (uniform_set_cache == nullptr || !p_shader_rid.is_valid() || p_storage == nullptr || !gbuffer_bucket_eligible_buffer.is_valid()) {
		return RID();
	}
	const RID record_buf = p_storage->get_record_buffer().is_valid() ? p_storage->get_record_buffer() : dummy_buffer;
	const RID inst_buf = instance_data_buffer.is_valid() ? instance_data_buffer : dummy_buffer;

	LocalVector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 0, p_gbuffer.depth_tex));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, p_gbuffer.instance_id_tex));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_gbuffer.material_bucket_tex));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 3, p_gbuffer.gbuffer_0_tex));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, p_gbuffer.gbuffer_1_tex));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, gbuffer_bucket_eligible_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, record_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, inst_buf));
	if (p_compute != nullptr) {
		for (uint32_t i = 0; i < COMPUTE_IMAGE_COUNT; i++) {
			if (p_compute->images[i].is_valid()) {
				uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, COMPUTE_IMAGE_BINDING_BASE + i, p_compute->images[i]));
			}
		}
	}
	return uniform_set_cache->get_cache_vec(p_shader_rid, RenderForwardClustered::TRANSFORMS_UNIFORM_SET, uniforms);
}

// GodotNext: nextgeo_shading_bins (#158, plan §21.4 N7).
bool NextGeoResolve::_ensure_binning() {
	if (binning_initialized) {
		return true;
	}
	if (binning_failed) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr) {
		return false;
	}
#ifdef REAL_T_IS_DOUBLE
	const String base_defines = "\n#define REAL_T_IS_DOUBLE\n";
#else
	const String base_defines = "";
#endif
	// GodotNext: nextgeo_resolve (#323). Use subgroup ballots in mixed-tile shading binning when supported.
	const bool use_subgroup_ballot = (rd->limit_get(RD::LIMIT_SUBGROUP_IN_SHADERS) & RD::SHADER_STAGE_COMPUTE_BIT) != 0 &&
			(rd->limit_get(RD::LIMIT_SUBGROUP_OPERATIONS) & (RD::SUBGROUP_BASIC_BIT | RD::SUBGROUP_BALLOT_BIT)) == (RD::SUBGROUP_BASIC_BIT | RD::SUBGROUP_BALLOT_BIT);
	const String binning_defines = use_subgroup_ballot ? (base_defines + "\n#define NEXTGEO_USE_SUBGROUP_BALLOT\n") : base_defines;
	binning_shader.initialize(Vector<String>({
			base_defines + "\n#define MODE_CLEAR\n",
			"\n#define MODE_COUNT\n" + binning_defines,
			base_defines + "\n#define MODE_PREFIX\n",
			"\n#define MODE_SCATTER\n" + binning_defines,
	}));
	binning_version = binning_shader.version_create();
	if (!binning_version.is_valid()) {
		binning_failed = true;
		return false;
	}
	for (uint32_t i = 0; i < BINNING_PASS_MAX; i++) {
		binning_pipelines[i] = rd->compute_pipeline_create(binning_shader.version_get_shader(binning_version, i));
		if (!binning_pipelines[i].is_valid()) {
			binning_failed = true;
			return false;
		}
	}
	binning_initialized = true;
	return true;
}

void NextGeoResolve::_ensure_bin_buffers(uint32_t p_bin_count, uint32_t p_pixel_capacity) {
	RenderingDevice *rd = RD::get_singleton();
	const uint32_t wanted_bins = round_up_pow2(p_bin_count, 16u);
	if (!shading_bin_state_buffer.is_valid() || wanted_bins > shading_bin_capacity) {
		for (RID *buffer : { &shading_bucket_bins_buffer, &shading_bin_state_buffer, &shading_args_buffer }) {
			if (buffer->is_valid()) {
				rd->free_rid(*buffer);
				*buffer = RID();
			}
		}
		shading_bin_capacity = wanted_bins;
		shading_bucket_bins_buffer = rd->storage_buffer_create(shading_bin_capacity * sizeof(uint32_t));
		shading_bin_state_buffer = rd->storage_buffer_create(shading_bin_capacity * RendererRD::NEXTGEO_SHADING_BIN_STATE_WORDS * sizeof(uint32_t));
		shading_args_buffer = rd->storage_buffer_create(shading_bin_capacity * RendererRD::NEXTGEO_SHADING_ARGS_WORDS * sizeof(uint32_t), Vector<uint8_t>(), RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
	}
	const uint32_t wanted_pixels = round_up_pow2(MAX(p_pixel_capacity, 64u), 256u);
	if (!shading_pixel_buffer.is_valid() || wanted_pixels > shading_pixel_capacity) {
		if (shading_pixel_buffer.is_valid()) {
			rd->free_rid(shading_pixel_buffer);
		}
		shading_pixel_capacity = wanted_pixels;
		shading_pixel_buffer = rd->storage_buffer_create(shading_pixel_capacity * sizeof(uint32_t));
	}
}

bool NextGeoResolve::bin(RendererVirtualMeshStorage *p_storage, RID p_visibility_tex, RID p_visible_clusters_buf, const Size2i &p_viewport_size, const Rect2i &p_region, RID p_material_bucket_tex) {
	binned = false;
	shading_bucket_bins.clear();
	if (buckets.is_empty() || p_storage == nullptr || !p_visibility_tex.is_valid() || !p_visible_clusters_buf.is_valid() || !bucket_table_buffer.is_valid()) {
		return false;
	}
	if (!_ensure() || !_ensure_binning()) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	if (rd == nullptr || uniform_set_cache == nullptr) {
		return false;
	}

	const uint32_t width = uint32_t(CLAMP(p_viewport_size.x, 1, int(RendererRD::NEXTGEO_SHADING_MAX_EXTENT)));
	const uint32_t height = uint32_t(CLAMP(p_viewport_size.y, 1, int(RendererRD::NEXTGEO_SHADING_MAX_EXTENT)));
	_ensure_bin_buffers(buckets.size(), width * height);
	if (!shading_bucket_bins_buffer.is_valid() || !shading_bin_state_buffer.is_valid() || !shading_args_buffer.is_valid() || !shading_pixel_buffer.is_valid()) {
		return false;
	}
	// Bin i is bucket i, for the buckets whose material shades in compute; the rest keep the tile quads.
	shading_bucket_bins.resize(buckets.size());
	for (uint32_t i = 0; i < buckets.size(); i++) {
		shading_bucket_bins[i] = is_bucket_compute(i) ? i : RendererRD::NEXTGEO_SHADING_BIN_NONE;
	}
	rd->buffer_update(shading_bucket_bins_buffer, 0, shading_bucket_bins.size() * sizeof(uint32_t), shading_bucket_bins.ptr());

	const RID record_buf = p_storage->get_record_buffer().is_valid() ? p_storage->get_record_buffer() : dummy_buffer;
	const RID mesh_buf = p_storage->get_mesh_record_buffer().is_valid() ? p_storage->get_mesh_record_buffer() : dummy_buffer;
	const RID cluster_buf = p_storage->get_cluster_buffer().is_valid() ? p_storage->get_cluster_buffer() : dummy_buffer;
	const RID patches_buf = diced_patches_buffer.is_valid() ? diced_patches_buffer : dummy_buffer;
	const RID page_buf = p_storage->get_page_buffer().is_valid() ? p_storage->get_page_buffer() : dummy_buffer;
	const RID voxels_buf = voxel_bricks_buffer.is_valid() ? voxel_bricks_buffer : dummy_buffer;
	const bool use_bucket_tex = material_bucket_written && p_material_bucket_tex.is_valid();
	const RID bucket_tex = use_bucket_tex ? p_material_bucket_tex : dummy_vis_tex;

	LocalVector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 0, p_visibility_tex));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, p_visible_clusters_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, record_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, mesh_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, cluster_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, shading_bucket_bins_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, shading_bin_state_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, shading_args_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, shading_pixel_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 9, bucket_table_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 10, patches_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 11, page_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 12, voxels_buf));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 13, bucket_tex));

	BinningPush push;
	push.viewport_width = width;
	push.viewport_height = height;
	push.bin_count = buckets.size();
	push.pixel_capacity = shading_pixel_capacity;
	push.flags = use_bucket_tex ? BINNING_FLAG_USE_BUCKET_TEX : 0u;
	if (p_region.size.x > 0 && p_region.size.y > 0) {
		push.region_min[0] = uint32_t(CLAMP(p_region.position.x, 0, int(width)));
		push.region_min[1] = uint32_t(CLAMP(p_region.position.y, 0, int(height)));
		push.region_max[0] = uint32_t(CLAMP(p_region.position.x + p_region.size.x, 0, int(width)));
		push.region_max[1] = uint32_t(CLAMP(p_region.position.y + p_region.size.y, 0, int(height)));
	} else {
		push.region_max[0] = width;
		push.region_max[1] = height;
	}

	const uint32_t tiles_x = (width + RendererRD::NEXTGEO_SHADING_TILE_SIZE - 1u) / RendererRD::NEXTGEO_SHADING_TILE_SIZE;
	const uint32_t tiles_y = (height + RendererRD::NEXTGEO_SHADING_TILE_SIZE - 1u) / RendererRD::NEXTGEO_SHADING_TILE_SIZE;
	const uint32_t groups[BINNING_PASS_MAX][2] = {
		{ (push.bin_count + 63u) / 64u, 1u },
		{ tiles_x, tiles_y },
		{ 1u, 1u },
		{ tiles_x, tiles_y },
	};
	RID pass_sets[BINNING_PASS_MAX];
	for (uint32_t pass = 0; pass < BINNING_PASS_MAX; pass++) {
		pass_sets[pass] = uniform_set_cache->get_cache_vec(binning_shader.version_get_shader(binning_version, pass), 0, uniforms);
		if (!pass_sets[pass].is_valid()) {
			shading_bucket_bins.clear();
			return false;
		}
	}
	RD::ComputeListID cl = rd->compute_list_begin();
	for (uint32_t pass = 0; pass < BINNING_PASS_MAX; pass++) {
		if (pass > 0u) {
			rd->compute_list_add_barrier(cl);
		}
		rd->compute_list_bind_compute_pipeline(cl, binning_pipelines[pass]);
		rd->compute_list_bind_uniform_set(cl, pass_sets[pass], 0);
		rd->compute_list_set_push_constant(cl, &push, sizeof(push));
		rd->compute_list_dispatch(cl, groups[pass][0], groups[pass][1], 1u);
	}
	rd->compute_list_end();

	binned = true;
	return true;
}

void NextGeoResolve::_prepare_compute_buckets(const ComputeStage &p_compute, RendererVirtualMeshStorage *p_storage, RID p_visibility_tex, RID p_visible_clusters_buf, SceneShaderForwardClustered::ShaderSpecialization p_stage_a_spec, const SceneShaderForwardClustered::ShaderSpecialization *p_stage_b_spec, bool p_use_directional_soft_shadow, bool p_gbuffer_active, LocalVector<ComputeBucket> &r_compute) {
	r_compute.clear();
	RenderingDevice *rd = RD::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	if (!binned || rd == nullptr || uniform_set_cache == nullptr || p_storage == nullptr) {
		return;
	}

	const RID vis_tex = p_visibility_tex.is_valid() ? p_visibility_tex : dummy_vis_tex;
	const RID clusters_buf = p_visible_clusters_buf.is_valid() ? p_visible_clusters_buf : dummy_buffer;
	const RID record_buf = p_storage->get_record_buffer().is_valid() ? p_storage->get_record_buffer() : dummy_buffer;
	const RID mesh_buf = p_storage->get_mesh_record_buffer().is_valid() ? p_storage->get_mesh_record_buffer() : dummy_buffer;
	const RID cluster_buf = p_storage->get_cluster_buffer().is_valid() ? p_storage->get_cluster_buffer() : dummy_buffer;
	const RID page_buf = p_storage->get_page_buffer().is_valid() ? p_storage->get_page_buffer() : dummy_buffer;
	const RID bucket_buf = bucket_table_buffer.is_valid() ? bucket_table_buffer : dummy_buffer;
	const RID inst_buf = instance_data_buffer.is_valid() ? instance_data_buffer : dummy_buffer;
	const RID spline_buf = p_storage->get_spline_buffer().is_valid() ? p_storage->get_spline_buffer() : dummy_buffer;
	const RID skin_palette_buf = p_storage->get_skin_palette_buffer().is_valid() ? p_storage->get_skin_palette_buffer() : dummy_buffer;
	const RID skin_inst_buf = p_storage->get_skin_instance_buffer().is_valid() ? p_storage->get_skin_instance_buffer() : dummy_buffer;
	const RID cluster_skin_buf = p_storage->get_cluster_skin_buffer().is_valid() ? p_storage->get_cluster_skin_buffer() : dummy_buffer;
	const RID patches_buf = diced_patches_buffer.is_valid() ? diced_patches_buffer : dummy_buffer;
	const RID attr_buf = p_storage->get_instance_attributes_buffer().is_valid() ? p_storage->get_instance_attributes_buffer() : dummy_buffer;
	const RID wind_params_buf = p_storage->get_wind_params_buffer().is_valid() ? p_storage->get_wind_params_buffer() : dummy_buffer;
	const RID wind_meshes_buf = p_storage->get_wind_meshes_buffer().is_valid() ? p_storage->get_wind_meshes_buffer() : dummy_buffer;
	const RID voxels_buf = voxel_bricks_buffer.is_valid() ? voxel_bricks_buffer : dummy_buffer;

	// The resolve set of the tile quads, with the pixel list at binding 7, the bin state and the images.
	LocalVector<RD::Uniform> resolve_uniforms;
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 0, vis_tex));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, clusters_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, record_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, mesh_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, cluster_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, page_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, bucket_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, shading_pixel_buffer));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, inst_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, COMPUTE_SHADING_BIN_STATE_BINDING, shading_bin_state_buffer));
	for (uint32_t i = 0; i < COMPUTE_IMAGE_COUNT; i++) {
		if (p_compute.images[i].is_valid()) {
			resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, COMPUTE_IMAGE_BINDING_BASE + i, p_compute.images[i]));
		}
	}
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 16, spline_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 17, skin_palette_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 18, skin_inst_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 19, cluster_skin_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 20, patches_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 21, attr_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 22, voxels_buf));
	// GodotNext: nextgeo_resolve (#323). Binding 23 aliases page_buf as a 16-byte aligned uvec4 view.
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 23, page_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 24, wind_params_buf));
	resolve_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 25, wind_meshes_buf));

	// GodotNext: nextgeo_gbuffer_resolve (#322). Stage A G-buffer compute bins also bind GBUFFER_0/1 at 26..27.
	const bool stage_a_gbuffer_ready = p_gbuffer_active && p_stage_b_spec == nullptr && p_compute.gbuffer_images[0].is_valid() && p_compute.gbuffer_images[1].is_valid();
	LocalVector<RD::Uniform> resolve_uniforms_gbuffer;
	if (stage_a_gbuffer_ready) {
		resolve_uniforms_gbuffer = resolve_uniforms;
		for (uint32_t i = 0; i < COMPUTE_GBUFFER_COUNT; i++) {
			resolve_uniforms_gbuffer.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, COMPUTE_GBUFFER_BINDING_BASE + i, p_compute.gbuffer_images[i]));
		}
	}

	for (uint32_t i = 0; i < buckets.size(); i++) {
		const MaterialBucket &bucket = buckets[i];
		// Only a bucket this frame's bin() binned has a pixel list; a compute form that failed since (in
		// Stage A) keeps the tile quads.
		if (bucket.shader == nullptr || bucket.material == nullptr || !is_bucket_binned(i) || !bucket.shader->has_resolve_compute()) {
			continue;
		}
		// GodotNext: nextgeo_gbuffer_resolve (#322). G-buffer-eligible buckets shade in the single material-free
		// Stage B pass rather than per-bucket forward Stage B.
		if (p_stage_b_spec != nullptr && p_gbuffer_active && is_bucket_gbuffer_eligible(i)) {
			continue;
		}
		const bool bucket_writes_gbuffer = stage_a_gbuffer_ready && is_bucket_gbuffer_eligible(i);
		const SceneShaderForwardClustered::ResolveComputeVariant variant = bucket_writes_gbuffer ? p_compute.gbuffer_variant : p_compute.variant;
		// The specialization of the bucket's tile quads.
		SceneShaderForwardClustered::ShaderSpecialization spec = p_stage_a_spec;
		if (p_stage_b_spec != nullptr) {
			spec = *p_stage_b_spec;
			spec.multimesh = 0;
			spec.multimesh_format_2d = 0;
			spec.multimesh_has_color = 0;
			spec.multimesh_has_custom_data = 0;
			spec.use_forward_gi = bucket.specialization.use_forward_gi;
			spec.use_light_soft_shadows = bucket.specialization.use_light_soft_shadows;
			spec.use_light_projector = bucket.specialization.use_light_projector;
			spec.use_directional_soft_shadows = p_use_directional_soft_shadow;
			spec.use_lightmap_specular = bucket.specialization.use_lightmap_specular;
			spec.material_feedback = bucket.specialization.material_feedback;
		} else if (bucket_writes_gbuffer) {
			spec.material_feedback = bucket.specialization.material_feedback;
		}
		ComputeBucket entry;
		entry.bucket = i;
		entry.writes_gbuffer = bucket_writes_gbuffer;
		entry.pipeline = bucket.shader->get_resolve_compute_pipeline(variant, spec);
		const RID shader_rid = bucket.shader->get_resolve_compute_shader(variant);
		if (!entry.pipeline.is_valid() || !shader_rid.is_valid()) {
			continue;
		}
		entry.sets[RenderForwardClustered::SCENE_UNIFORM_SET] = uniform_set_cache->get_cache_vec(shader_rid, RenderForwardClustered::SCENE_UNIFORM_SET, p_compute.scene_uniforms);
		entry.sets[RenderForwardClustered::RENDER_PASS_UNIFORM_SET] = uniform_set_cache->get_cache_vec(shader_rid, RenderForwardClustered::RENDER_PASS_UNIFORM_SET, p_compute.pass_uniforms);
		entry.sets[RenderForwardClustered::TRANSFORMS_UNIFORM_SET] = uniform_set_cache->get_cache_vec(shader_rid, RenderForwardClustered::TRANSFORMS_UNIFORM_SET, bucket_writes_gbuffer ? resolve_uniforms_gbuffer : resolve_uniforms);
		if (bucket.material_uniform_set.is_valid()) {
			Vector<RD::Uniform> material_uniforms;
			// GodotNext: nextgeo_texture_cache_refresh (#305). Streaming texture swaps refresh texture_cache in
			// place; this guards against a texture freed mid-frame before update_dirty_resources().
			bool textures_valid = bucket.material->get_parameter_uniforms(material_uniforms, bucket.shader->texture_uniforms, bucket.shader->ubo_size, true);
			for (const RD::Uniform &uniform : material_uniforms) {
				if (uniform.uniform_type == RD::UNIFORM_TYPE_TEXTURE) {
					textures_valid = textures_valid && uniform.get_id_count() > 0;
					for (uint32_t j = 0; j < uniform.get_id_count(); j++) {
						textures_valid = textures_valid && rd->texture_is_valid(uniform.get_id(j));
					}
				}
			}
			if (!textures_valid) {
				RendererRD::MaterialStorage::get_singleton()->material_queue_texture_update(bucket.material->get_self());
				continue;
			}
			if (!material_uniforms.is_empty()) {
				LocalVector<RD::Uniform> material_list;
				for (const RD::Uniform &uniform : material_uniforms) {
					material_list.push_back(uniform);
				}
				entry.sets[RenderForwardClustered::MATERIAL_UNIFORM_SET] = uniform_set_cache->get_cache_vec(shader_rid, RenderForwardClustered::MATERIAL_UNIFORM_SET, material_list);
			}
			// The tile quads bind a material set here; a dispatch without one would leave the bucket unshaded.
			if (!entry.sets[RenderForwardClustered::MATERIAL_UNIFORM_SET].is_valid()) {
				continue;
			}
		}
		if (!entry.sets[RenderForwardClustered::SCENE_UNIFORM_SET].is_valid() || !entry.sets[RenderForwardClustered::RENDER_PASS_UNIFORM_SET].is_valid() || !entry.sets[RenderForwardClustered::TRANSFORMS_UNIFORM_SET].is_valid()) {
			continue;
		}
		r_compute.push_back(entry);
	}
}

uint32_t NextGeoResolve::_dispatch_compute_buckets(RD::ComputeListID p_cl, const LocalVector<ComputeBucket> &p_compute, bool p_stage_b, uint32_t p_flags, bool p_reverse_cull, bool p_stage_a_motion, bool p_reset_velocity, float p_vertex_offset_default) {
	RenderingDevice *rd = RD::get_singleton();
	if (p_compute.is_empty() || rd == nullptr || !shading_args_buffer.is_valid()) {
		return 0;
	}
	uint32_t dispatches = 0;
	for (const ComputeBucket &entry : p_compute) {
		const MaterialBucket &bucket = buckets[entry.bucket];
		rd->compute_list_bind_compute_pipeline(p_cl, entry.pipeline);
		for (uint32_t set = 0; set < 4; set++) {
			if (entry.sets[set].is_valid()) {
				rd->compute_list_bind_uniform_set(p_cl, entry.sets[set], set);
			}
		}
		bucket.material->set_as_used();

		const bool writes_vertex = bucket.shader != nullptr && bucket.shader->uses_vertex;
		uint32_t compute_flags = p_flags;
		if (!p_stage_b && p_stage_a_motion && !writes_vertex) {
			compute_flags |= COMPUTE_FLAG_SKIP_VELOCITY;
		}
		const bool write_velocity = (!p_stage_b && p_stage_a_motion && writes_vertex) || (p_stage_b && (compute_flags & COMPUTE_FLAG_SKIP_VELOCITY) == 0u);

		ResolvePush push;
		push.bucket_id = entry.bucket;
		push.material_feedback_index = (p_stage_b || entry.writes_gbuffer) ? bucket.material_feedback_index : UINT32_MAX;
		push.tile_list_base = compute_flags;
		push.cull_sign = p_reverse_cull ? -1.0f : 1.0f;
		push.vertex_offset_max = writes_vertex && bucket.material != nullptr ? bucket.material->get_effective_vertex_offset_max(p_vertex_offset_default) : 0.0f;
		push.flags = (writes_vertex ? RESOLVE_FLAG_VERTEX_OFFSET : 0u) | (write_velocity ? RESOLVE_FLAG_WRITE_VELOCITY : 0u) | (p_reset_velocity ? RESOLVE_FLAG_RESET_VELOCITY : 0u) | RESOLVE_FLAG_SKIP_BUCKET_CHECK;
		push.bucket_depth = 0.0f;
		rd->compute_list_set_push_constant(p_cl, &push, sizeof(push));
		rd->compute_list_dispatch_indirect(p_cl, shading_args_buffer, entry.bucket * RendererRD::NEXTGEO_SHADING_ARGS_WORDS * sizeof(uint32_t));
		dispatches++;
	}
	return dispatches;
}

uint32_t NextGeoResolve::draw_stage_a(RendererVirtualMeshStorage *p_storage, RID p_visibility_tex, RID p_visible_clusters_buf, RID p_framebuffer, RID p_render_base_uniform_set, RID p_rp_uniform_set, SceneShaderForwardClustered::ShaderSpecialization p_base_specialization, bool p_using_voxelgi, bool p_reverse_cull, const Rect2 &p_region, bool p_megalights_inputs, bool &r_request_redraw, const ComputeStage *p_compute, bool p_with_velocity, bool p_reset_velocity, float p_vertex_offset_default, bool p_use_material_depth, bool p_material_depth_d16, bool p_gbuffer_active, RID p_gbuffer_framebuffer) {
	if (buckets.is_empty() || current_max_tiles == 0 || !p_framebuffer.is_valid() || !indirect_args_buffer.is_valid()) {
		return 0;
	}
	RenderingDevice *rd = RD::get_singleton();
	if (rd == nullptr) {
		return 0;
	}

	const bool gbuffer_enabled = p_gbuffer_active && p_gbuffer_framebuffer.is_valid();
	// GodotNext: megalights_inputs (#136), nextgeo_vertex_offset (#164), nextgeo_gbuffer_resolve (#322).
	SceneShaderForwardClustered::PipelineVersion version = SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES;
	SceneShaderForwardClustered::PipelineVersion gbuffer_version = SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_GBUFFER;
	if (p_with_velocity) {
		if (p_megalights_inputs) {
			version = p_using_voxelgi ? SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_VOXEL_GI_ML_MOTION : SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_ML_MOTION;
			gbuffer_version = p_using_voxelgi ? SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_VOXEL_GI_ML_MOTION_GBUFFER : SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_ML_MOTION_GBUFFER;
		} else {
			version = p_using_voxelgi ? SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_VOXEL_GI_MOTION : SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_MOTION;
			gbuffer_version = p_using_voxelgi ? SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_VOXEL_GI_MOTION_GBUFFER : SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_MOTION_GBUFFER;
		}
	} else if (p_megalights_inputs) {
		version = p_using_voxelgi ? SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_VOXEL_GI_ML : SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_ML;
		gbuffer_version = p_using_voxelgi ? SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_VOXEL_GI_ML_GBUFFER : SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_ML_GBUFFER;
	} else if (p_using_voxelgi) {
		version = SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_VOXEL_GI;
		gbuffer_version = SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_GUIDES_VOXEL_GI_GBUFFER;
	}

	SceneShaderForwardClustered::ShaderSpecialization stage_a_spec = p_base_specialization;
	stage_a_spec.multimesh = 0;
	stage_a_spec.multimesh_format_2d = 0;
	stage_a_spec.multimesh_has_color = 0;
	stage_a_spec.multimesh_has_custom_data = 0;
	stage_a_spec.material_feedback = 0;

	// GodotNext: nextgeo_shading_bins (#158). The buckets that shade through their bins; the tile quads
	// shade the rest, and Stage A loads its targets, so the draw list opens only when a bucket needs it.
	LocalVector<ComputeBucket> compute;
	LocalVector<bool> compute_bucket;
	if (p_compute != nullptr) {
		_prepare_compute_buckets(*p_compute, p_storage, p_visibility_tex, p_visible_clusters_buf, stage_a_spec, nullptr, false, gbuffer_enabled, compute);
		compute_bucket.resize_initialized(buckets.size());
		for (const ComputeBucket &entry : compute) {
			compute_bucket[entry.bucket] = true;
		}
	}
	bool gbuffer_tile_quads = false;
	bool plain_tile_quads = false;
	for (uint32_t i = 0; i < buckets.size(); i++) {
		if (buckets[i].shader == nullptr || buckets[i].material == nullptr) {
			continue;
		}
		if (!compute_bucket.is_empty() && compute_bucket[i]) {
			continue;
		}
		if (gbuffer_enabled && is_bucket_gbuffer_eligible(i)) {
			gbuffer_tile_quads = true;
		} else {
			plain_tile_quads = true;
		}
	}
	uint32_t draws = 0;
	auto draw_tile_quad_pass = [&](RID p_fb, SceneShaderForwardClustered::PipelineVersion p_ver, bool p_for_gbuffer) {
		const RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(p_fb);
		RD::DrawListID dl = rd->draw_list_begin(p_fb, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, p_region);
		rd->draw_list_bind_uniform_set(dl, p_render_base_uniform_set, RenderForwardClustered::SCENE_UNIFORM_SET);
		rd->draw_list_bind_uniform_set(dl, p_rp_uniform_set, RenderForwardClustered::RENDER_PASS_UNIFORM_SET);

		RID prev_pipeline;
		RID prev_shader_rid;
		RID prev_resolve_set;
		RID prev_material_set;

		for (uint32_t i = 0; i < buckets.size(); i++) {
			const MaterialBucket &bucket = buckets[i];
			if (bucket.shader == nullptr || bucket.material == nullptr) {
				continue;
			}
			if (bucket.shader->uses_time) {
				r_request_redraw = true;
			}
			if (!compute_bucket.is_empty() && compute_bucket[i]) {
				continue;
			}
			const bool bucket_is_gbuffer = gbuffer_enabled && is_bucket_gbuffer_eligible(i);
			if (bucket_is_gbuffer != p_for_gbuffer) {
				continue;
			}

			const bool writes_vertex = bucket.shader->uses_vertex;
			SceneShaderForwardClustered::ShaderSpecialization bucket_spec = stage_a_spec;
			if (p_for_gbuffer) {
				bucket_spec.material_feedback = bucket.specialization.material_feedback;
			}

			SceneShaderForwardClustered::ShaderData::PipelineKey key;
			key.vertex_format_id = RD::INVALID_ID;
			key.framebuffer_format_id = fb_format;
			key.cull_mode = RD::POLYGON_CULL_DISABLED;
			key.primitive_type = RSE::PRIMITIVE_TRIANGLES;
			key.version = p_ver;
			key.color_pass_flags = 0;
			key.shader_specialization = bucket_spec;
			key.wireframe = false;
			key.ubershader = 0;
			// GodotNext: nextgeo_vertex_offset (#164). In Stage A motion mode, non-WPO buckets keep
			// visibility_export's rigid motion vectors untouched; only WPO buckets write velocity.
			key.zero_velocity_write = (p_with_velocity && !writes_vertex) ? 1 : 0;
			key.use_material_depth = p_use_material_depth ? 1u : 0u;

			const uint32_t key_hash = key.hash();
			const RID pipeline = bucket.shader->pipeline_hash_map.get_pipeline(key, key_hash, true, RSE::PIPELINE_SOURCE_SPECIALIZATION);
			if (!pipeline.is_valid()) {
				continue;
			}

			const RID shader_rid = bucket.shader->get_shader_variant(p_ver, 0, false);
			const RID resolve_set = (shader_rid == prev_shader_rid && prev_resolve_set.is_valid()) ? prev_resolve_set : _build_resolve_uniform_set(shader_rid, p_storage, p_visibility_tex, p_visible_clusters_buf);
			if (!resolve_set.is_valid()) {
				continue;
			}

			if (pipeline != prev_pipeline) {
				rd->draw_list_bind_render_pipeline(dl, pipeline);
				prev_pipeline = pipeline;
			}
			if (resolve_set != prev_resolve_set) {
				rd->draw_list_bind_uniform_set(dl, resolve_set, RenderForwardClustered::TRANSFORMS_UNIFORM_SET);
				prev_resolve_set = resolve_set;
				prev_shader_rid = shader_rid;
			}
			if (bucket.material_uniform_set.is_valid() && bucket.material_uniform_set != prev_material_set) {
				rd->draw_list_bind_uniform_set(dl, bucket.material_uniform_set, RenderForwardClustered::MATERIAL_UNIFORM_SET);
				prev_material_set = bucket.material_uniform_set;
			}
			bucket.material->set_as_used();

			ResolvePush push;
			push.bucket_id = i;
			push.material_feedback_index = p_for_gbuffer ? bucket.material_feedback_index : UINT32_MAX;
			push.tile_list_base = i * current_max_tiles;
			push.cull_sign = p_reverse_cull ? -1.0f : 1.0f;
			push.vertex_offset_max = writes_vertex ? bucket.material->get_effective_vertex_offset_max(p_vertex_offset_default) : 0.0f;
			push.flags = (writes_vertex ? RESOLVE_FLAG_VERTEX_OFFSET : 0u) | ((p_with_velocity && writes_vertex) ? RESOLVE_FLAG_WRITE_VELOCITY : 0u) | (p_reset_velocity ? RESOLVE_FLAG_RESET_VELOCITY : 0u) | (p_use_material_depth ? RESOLVE_FLAG_SKIP_BUCKET_CHECK : 0u);
			push.bucket_depth = p_use_material_depth ? bucket_to_depth(i, p_material_depth_d16) : 0.0f;
			rd->draw_list_set_push_constant(dl, &push, sizeof(push));
			rd->draw_list_draw_indirect(dl, false, indirect_args_buffer, i * 16u, 1, 0);
			draws++;
		}

		rd->draw_list_end();
	};
	if (gbuffer_tile_quads) {
		draw_tile_quad_pass(p_gbuffer_framebuffer, gbuffer_version, true);
	}
	if (plain_tile_quads) {
		draw_tile_quad_pass(p_framebuffer, version, false);
	}
	// GodotNext: nextgeo_shading_bins (#158). Then each compute bucket's bin, in one compute list.
	if (!compute.is_empty()) {
		for (const ComputeBucket &entry : compute) {
			if (buckets[entry.bucket].shader->uses_time) {
				r_request_redraw = true;
			}
		}
		RD::ComputeListID cl = rd->compute_list_begin();
		const uint32_t dispatches = _dispatch_compute_buckets(cl, compute, false, p_compute->flags, p_reverse_cull, p_with_velocity, p_reset_velocity, p_vertex_offset_default);
		rd->compute_list_end();
		draws += dispatches;
		s_last_published_stage_a_compute.store(dispatches, std::memory_order_relaxed);
	}
	s_last_published_stage_a_draws.store(draws, std::memory_order_relaxed);
	return draws;
}

bool NextGeoResolve::draw_stage_b(RendererVirtualMeshStorage *p_storage, RID p_visibility_tex, RID p_visible_clusters_buf, RID p_framebuffer, BitField<RD::DrawFlags> p_draw_flags, const Vector<Color> &p_clear_colors, RID p_render_base_uniform_set, RID p_rp_uniform_set, uint32_t p_pipeline_color_pass_flags, bool p_zero_velocity_write, bool p_use_directional_soft_shadow, SceneShaderForwardClustered::ShaderSpecialization p_base_specialization, bool p_reverse_cull, const Rect2 &p_region, bool &r_request_redraw, uint32_t &r_draws, const ComputeStage *p_compute, bool p_reset_velocity, float p_vertex_offset_default, bool p_use_material_depth, bool p_material_depth_d16, const GBufferTargets *p_gbuffer) {
	r_draws = 0;
	if (buckets.is_empty() || current_max_tiles == 0 || !p_framebuffer.is_valid() || !indirect_args_buffer.is_valid()) {
		return false;
	}
	RenderingDevice *rd = RD::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	if (rd == nullptr) {
		return false;
	}

	const RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(p_framebuffer);
	const SceneShaderForwardClustered::PipelineVersion version = SceneShaderForwardClustered::PIPELINE_VERSION_VISIBILITY_RESOLVE_COLOR;

	// GodotNext: nextgeo_gbuffer_resolve (#322, plan v3.9.27 §5 D7, §7.4). Prepare the single material-free
	// Stage B lighting pass before opening the draw list; if anything fails to compile/bind, fall back
	// transparently to per-bucket forward Stage B so every pixel still shades cleanly.
	SceneShaderForwardClustered *scene_shader = SceneShaderForwardClustered::get_singleton();
	bool gbuffer_active = p_gbuffer != nullptr &&
			scene_shader != nullptr &&
			get_gbuffer_bucket_count() > 0u &&
			p_gbuffer->depth_tex.is_valid() &&
			p_gbuffer->instance_id_tex.is_valid() &&
			p_gbuffer->material_bucket_tex.is_valid() &&
			p_gbuffer->gbuffer_0_tex.is_valid() &&
			p_gbuffer->gbuffer_1_tex.is_valid();
	RID gb_gfx_pipeline;
	RID gb_gfx_sets[3];
	RID gb_compute_pipeline;
	RID gb_compute_sets[3];
	GBufferLightingPush gb_push;
	if (gbuffer_active) {
		_ensure_gbuffer_eligible_buffer(buckets.size());
		if (!gbuffer_bucket_eligible_buffer.is_valid()) {
			gbuffer_active = false;
		} else {
			gbuffer_bucket_eligible_words.resize(buckets.size());
			SceneShaderForwardClustered::ShaderSpecialization gb_spec = p_base_specialization;
			gb_spec.multimesh = 0;
			gb_spec.multimesh_format_2d = 0;
			gb_spec.multimesh_has_color = 0;
			gb_spec.multimesh_has_custom_data = 0;
			gb_spec.use_forward_gi = 0;
			gb_spec.use_light_soft_shadows = 0;
			gb_spec.use_light_projector = 0;
			gb_spec.use_directional_soft_shadows = p_use_directional_soft_shadow;
			gb_spec.use_lightmap_specular = 0;
			gb_spec.material_feedback = 0;
			for (uint32_t i = 0; i < buckets.size(); i++) {
				const bool elig = is_bucket_gbuffer_eligible(i);
				gbuffer_bucket_eligible_words[i] = elig ? 1u : 0u;
				if (elig) {
					gb_spec.use_forward_gi |= buckets[i].specialization.use_forward_gi;
					gb_spec.use_light_soft_shadows |= buckets[i].specialization.use_light_soft_shadows;
					gb_spec.use_light_projector |= buckets[i].specialization.use_light_projector;
				}
			}
			rd->buffer_update(gbuffer_bucket_eligible_buffer, 0, gbuffer_bucket_eligible_words.size() * sizeof(uint32_t), gbuffer_bucket_eligible_words.ptr());

			const uint32_t vw = uint32_t(MAX(p_gbuffer->viewport_size.x, 0));
			const uint32_t vh = uint32_t(MAX(p_gbuffer->viewport_size.y, 0));
			if (p_region.size.x > 0.0f && p_region.size.y > 0.0f) {
				const uint32_t rx0 = uint32_t(CLAMP(int(p_region.position.x), 0, int(vw)));
				const uint32_t ry0 = uint32_t(CLAMP(int(p_region.position.y), 0, int(vh)));
				const uint32_t rx1 = uint32_t(CLAMP(int(p_region.position.x + p_region.size.x), 0, int(vw)));
				const uint32_t ry1 = uint32_t(CLAMP(int(p_region.position.y + p_region.size.y), 0, int(vh)));
				gb_push.region_x = rx0;
				gb_push.region_y = ry0;
				gb_push.region_w = rx1 > rx0 ? (rx1 - rx0) : 0u;
				gb_push.region_h = ry1 > ry0 ? (ry1 - ry0) : 0u;
			} else {
				gb_push.region_x = 0u;
				gb_push.region_y = 0u;
				gb_push.region_w = vw;
				gb_push.region_h = vh;
			}
			gb_push.bucket_count = buckets.size();
			gb_push.flags = p_compute != nullptr ? p_compute->flags : 0u;

			if (p_compute != nullptr) {
				const RID shader_rid = scene_shader->get_gbuffer_lighting_compute_shader(p_pipeline_color_pass_flags);
				gb_compute_pipeline = scene_shader->get_gbuffer_lighting_compute_pipeline(p_pipeline_color_pass_flags, gb_spec);
				if (uniform_set_cache != nullptr && shader_rid.is_valid() && gb_compute_pipeline.is_valid()) {
					gb_compute_sets[RenderForwardClustered::SCENE_UNIFORM_SET] = uniform_set_cache->get_cache_vec(shader_rid, RenderForwardClustered::SCENE_UNIFORM_SET, p_compute->scene_uniforms);
					gb_compute_sets[RenderForwardClustered::RENDER_PASS_UNIFORM_SET] = uniform_set_cache->get_cache_vec(shader_rid, RenderForwardClustered::RENDER_PASS_UNIFORM_SET, p_compute->pass_uniforms);
					gb_compute_sets[RenderForwardClustered::TRANSFORMS_UNIFORM_SET] = _build_gbuffer_lighting_uniform_set(shader_rid, p_storage, *p_gbuffer, p_compute);
				}
				if (!gb_compute_pipeline.is_valid() || !gb_compute_sets[0].is_valid() || !gb_compute_sets[1].is_valid() || !gb_compute_sets[2].is_valid()) {
					gbuffer_active = false;
				}
			} else {
				const RID shader_rid = scene_shader->get_gbuffer_lighting_shader(p_pipeline_color_pass_flags);
				gb_gfx_pipeline = scene_shader->get_gbuffer_lighting_pipeline(fb_format, p_pipeline_color_pass_flags, p_zero_velocity_write, gb_spec);
				if (uniform_set_cache != nullptr && shader_rid.is_valid() && gb_gfx_pipeline.is_valid() && p_gbuffer->scene_uniforms != nullptr && p_gbuffer->pass_uniforms != nullptr && !p_gbuffer->scene_uniforms->is_empty() && !p_gbuffer->pass_uniforms->is_empty()) {
					LocalVector<RD::Uniform> scene_vec;
					scene_vec.reserve(p_gbuffer->scene_uniforms->size());
					for (const RD::Uniform &u : *p_gbuffer->scene_uniforms) {
						scene_vec.push_back(u);
					}
					gb_gfx_sets[RenderForwardClustered::SCENE_UNIFORM_SET] = uniform_set_cache->get_cache_vec(shader_rid, RenderForwardClustered::SCENE_UNIFORM_SET, scene_vec);
					gb_gfx_sets[RenderForwardClustered::RENDER_PASS_UNIFORM_SET] = uniform_set_cache->get_cache_vec(shader_rid, RenderForwardClustered::RENDER_PASS_UNIFORM_SET, *p_gbuffer->pass_uniforms);
					gb_gfx_sets[RenderForwardClustered::TRANSFORMS_UNIFORM_SET] = _build_gbuffer_lighting_uniform_set(shader_rid, p_storage, *p_gbuffer, nullptr);
				}
				if (!gb_gfx_pipeline.is_valid() || !gb_gfx_sets[0].is_valid() || !gb_gfx_sets[1].is_valid() || !gb_gfx_sets[2].is_valid()) {
					gbuffer_active = false;
				}
			}
		}
	}

	// GodotNext: nextgeo_shading_bins (#158). The buckets that shade through their bins. The draw list
	// still opens first: it applies the colour pass's clears, then the tile quads shade the other buckets.
	LocalVector<ComputeBucket> compute;
	LocalVector<bool> compute_bucket;
	if (p_compute != nullptr) {
		_prepare_compute_buckets(*p_compute, p_storage, p_visibility_tex, p_visible_clusters_buf, SceneShaderForwardClustered::ShaderSpecialization(), &p_base_specialization, p_use_directional_soft_shadow, gbuffer_active, compute);
		compute_bucket.resize_initialized(buckets.size());
		for (const ComputeBucket &entry : compute) {
			compute_bucket[entry.bucket] = true;
		}
	}

	uint32_t stage_b_gbuffer_dispatches = 0;

	RD::DrawListID dl = rd->draw_list_begin(p_framebuffer, p_draw_flags, p_clear_colors, 0.0f, 0u, p_region);
	rd->draw_list_bind_uniform_set(dl, p_render_base_uniform_set, RenderForwardClustered::SCENE_UNIFORM_SET);
	rd->draw_list_bind_uniform_set(dl, p_rp_uniform_set, RenderForwardClustered::RENDER_PASS_UNIFORM_SET);

	if (gbuffer_active && p_compute == nullptr) {
		rd->draw_list_bind_render_pipeline(dl, gb_gfx_pipeline);
		rd->draw_list_bind_uniform_set(dl, gb_gfx_sets[0], RenderForwardClustered::SCENE_UNIFORM_SET);
		rd->draw_list_bind_uniform_set(dl, gb_gfx_sets[1], RenderForwardClustered::RENDER_PASS_UNIFORM_SET);
		rd->draw_list_bind_uniform_set(dl, gb_gfx_sets[2], RenderForwardClustered::TRANSFORMS_UNIFORM_SET);
		rd->draw_list_set_push_constant(dl, &gb_push, sizeof(gb_push));
		rd->draw_list_draw(dl, false, 1u, 3u);
		r_draws++;
		stage_b_gbuffer_dispatches = 1u;
		// Restore SceneForwardClustered Set 0/1 for any ineligible fallback tile-quad buckets in this draw list.
		rd->draw_list_bind_uniform_set(dl, p_render_base_uniform_set, RenderForwardClustered::SCENE_UNIFORM_SET);
		rd->draw_list_bind_uniform_set(dl, p_rp_uniform_set, RenderForwardClustered::RENDER_PASS_UNIFORM_SET);
	}

	RID prev_pipeline;
	RID prev_shader_rid;
	RID prev_resolve_set;
	RID prev_material_set;

	for (uint32_t i = 0; i < buckets.size(); i++) {
		const MaterialBucket &bucket = buckets[i];
		if (bucket.shader == nullptr || bucket.material == nullptr) {
			continue;
		}
		if (bucket.shader->uses_time) {
			r_request_redraw = true;
		}
		if (gbuffer_active && is_bucket_gbuffer_eligible(i)) {
			continue;
		}
		if (!compute_bucket.is_empty() && compute_bucket[i]) {
			continue;
		}

		SceneShaderForwardClustered::ShaderSpecialization spec = p_base_specialization;
		spec.multimesh = 0;
		spec.multimesh_format_2d = 0;
		spec.multimesh_has_color = 0;
		spec.multimesh_has_custom_data = 0;
		spec.use_forward_gi = bucket.specialization.use_forward_gi;
		spec.use_light_soft_shadows = bucket.specialization.use_light_soft_shadows;
		spec.use_light_projector = bucket.specialization.use_light_projector;
		spec.use_directional_soft_shadows = p_use_directional_soft_shadow;
		spec.use_lightmap_specular = bucket.specialization.use_lightmap_specular;
		spec.material_feedback = bucket.specialization.material_feedback;

		SceneShaderForwardClustered::ShaderData::PipelineKey key;
		key.vertex_format_id = RD::INVALID_ID;
		key.framebuffer_format_id = fb_format;
		key.cull_mode = RD::POLYGON_CULL_DISABLED;
		key.primitive_type = RSE::PRIMITIVE_TRIANGLES;
		key.version = version;
		key.color_pass_flags = p_pipeline_color_pass_flags;
		key.shader_specialization = spec;
		key.wireframe = false;
		key.ubershader = 0;
		key.zero_velocity_write = p_zero_velocity_write ? 1 : 0;
		key.use_material_depth = p_use_material_depth ? 1u : 0u;

		const uint32_t key_hash = key.hash();
		const RID pipeline = bucket.shader->pipeline_hash_map.get_pipeline(key, key_hash, true, RSE::PIPELINE_SOURCE_SPECIALIZATION);
		if (!pipeline.is_valid()) {
			continue;
		}

		const RID shader_rid = bucket.shader->get_shader_variant(version, p_pipeline_color_pass_flags, false);
		const RID resolve_set = (shader_rid == prev_shader_rid && prev_resolve_set.is_valid()) ? prev_resolve_set : _build_resolve_uniform_set(shader_rid, p_storage, p_visibility_tex, p_visible_clusters_buf);
		if (!resolve_set.is_valid()) {
			continue;
		}

		if (pipeline != prev_pipeline) {
			rd->draw_list_bind_render_pipeline(dl, pipeline);
			prev_pipeline = pipeline;
		}
		if (resolve_set != prev_resolve_set) {
			rd->draw_list_bind_uniform_set(dl, resolve_set, RenderForwardClustered::TRANSFORMS_UNIFORM_SET);
			prev_resolve_set = resolve_set;
			prev_shader_rid = shader_rid;
		}
		if (bucket.material_uniform_set.is_valid() && bucket.material_uniform_set != prev_material_set) {
			rd->draw_list_bind_uniform_set(dl, bucket.material_uniform_set, RenderForwardClustered::MATERIAL_UNIFORM_SET);
			prev_material_set = bucket.material_uniform_set;
		}
		bucket.material->set_as_used();

		const bool writes_vertex = bucket.shader->uses_vertex;
		const bool write_velocity = !p_zero_velocity_write && (p_pipeline_color_pass_flags & SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS) != 0;

		ResolvePush push;
		push.bucket_id = i;
		push.material_feedback_index = bucket.material_feedback_index;
		push.tile_list_base = i * current_max_tiles;
		push.cull_sign = p_reverse_cull ? -1.0f : 1.0f;
		push.vertex_offset_max = writes_vertex ? bucket.material->get_effective_vertex_offset_max(p_vertex_offset_default) : 0.0f;
		push.flags = (writes_vertex ? RESOLVE_FLAG_VERTEX_OFFSET : 0u) | (write_velocity ? RESOLVE_FLAG_WRITE_VELOCITY : 0u) | (p_reset_velocity ? RESOLVE_FLAG_RESET_VELOCITY : 0u) | (p_use_material_depth ? RESOLVE_FLAG_SKIP_BUCKET_CHECK : 0u);
		push.bucket_depth = p_use_material_depth ? bucket_to_depth(i, p_material_depth_d16) : 0.0f;
		rd->draw_list_set_push_constant(dl, &push, sizeof(push));
		rd->draw_list_draw_indirect(dl, false, indirect_args_buffer, i * 16u, 1, 0);
		r_draws++;
	}

	rd->draw_list_end();
	// GodotNext: nextgeo_shading_bins (#158), nextgeo_gbuffer_resolve (#322).
	const bool run_gb_compute = gbuffer_active && p_compute != nullptr && gb_push.region_w > 0u && gb_push.region_h > 0u;
	if (run_gb_compute || !compute.is_empty()) {
		uint32_t stage_b_compute_dispatches = 0;
		RD::ComputeListID cl = rd->compute_list_begin();
		if (run_gb_compute) {
			rd->compute_list_bind_compute_pipeline(cl, gb_compute_pipeline);
			rd->compute_list_bind_uniform_set(cl, gb_compute_sets[0], RenderForwardClustered::SCENE_UNIFORM_SET);
			rd->compute_list_bind_uniform_set(cl, gb_compute_sets[1], RenderForwardClustered::RENDER_PASS_UNIFORM_SET);
			rd->compute_list_bind_uniform_set(cl, gb_compute_sets[2], RenderForwardClustered::TRANSFORMS_UNIFORM_SET);
			rd->compute_list_set_push_constant(cl, &gb_push, sizeof(gb_push));
			rd->compute_list_dispatch(cl, (gb_push.region_w + 7u) / 8u, (gb_push.region_h + 7u) / 8u, 1u);
			r_draws++;
			stage_b_compute_dispatches++;
			stage_b_gbuffer_dispatches = 1u;
		}
		if (!compute.is_empty()) {
			const uint32_t dispatches = _dispatch_compute_buckets(cl, compute, true, p_compute->flags, p_reverse_cull, false, p_reset_velocity, p_vertex_offset_default);
			r_draws += dispatches;
			stage_b_compute_dispatches += dispatches;
		}
		rd->compute_list_end();
		s_last_published_stage_b_compute.store(stage_b_compute_dispatches, std::memory_order_relaxed);
	}
	s_last_published_stage_b_gbuffer_dispatches.store(stage_b_gbuffer_dispatches, std::memory_order_relaxed);
	s_last_published_stage_b_draws.store(r_draws, std::memory_order_relaxed);
	return true;
}

void NextGeoResolve::free_resources() {
	if (!pending_stats_tokens.is_empty()) {
		MutexLock lock(s_stats_registry_mutex);
		for (uint64_t token : pending_stats_tokens) {
			s_stats_registry.erase(token);
		}
		pending_stats_tokens.clear();
	}
	RenderingDevice *rd = RD::get_singleton();
	if (rd != nullptr) {
		if (indirect_args_buffer.is_valid()) {
			rd->free_rid(indirect_args_buffer);
		}
		if (tile_list_buffer.is_valid()) {
			rd->free_rid(tile_list_buffer);
		}
		if (bucket_table_buffer.is_valid()) {
			rd->free_rid(bucket_table_buffer);
		}
		if (instance_data_buffer.is_valid()) {
			rd->free_rid(instance_data_buffer);
		}
		if (gbuffer_bucket_eligible_buffer.is_valid()) {
			rd->free_rid(gbuffer_bucket_eligible_buffer);
		}
		if (dummy_buffer.is_valid()) {
			rd->free_rid(dummy_buffer);
		}
		if (dummy_vis_tex.is_valid()) {
			rd->free_rid(dummy_vis_tex);
		}
		if (dummy_bucket_tex.is_valid()) {
			rd->free_rid(dummy_bucket_tex);
		}
		if (resolve_stats_buffer.is_valid()) {
			rd->free_rid(resolve_stats_buffer);
		}
		for (RID &ring : resolve_stats_ring) {
			if (ring.is_valid()) {
				rd->free_rid(ring);
			}
		}
		if (classify_version.is_valid()) {
			classify_shader.version_free(classify_version);
		}
		if (material_depth_version.is_valid()) {
			material_depth_shader.version_free(material_depth_version);
		}
		// GodotNext: nextgeo_shading_bins (#158)
		for (RID buffer : { shading_bucket_bins_buffer, shading_bin_state_buffer, shading_args_buffer, shading_pixel_buffer }) {
			if (buffer.is_valid()) {
				rd->free_rid(buffer);
			}
		}
		if (binning_version.is_valid()) {
			binning_shader.version_free(binning_version);
		}
	}
	indirect_args_buffer = RID();
	indirect_bucket_capacity = 0;
	tile_list_buffer = RID();
	tile_list_word_capacity = 0;
	bucket_table_buffer = RID();
	bucket_table_byte_capacity = 0;
	instance_data_buffer = RID();
	instance_data_byte_capacity = 0;
	gbuffer_bucket_eligible_buffer = RID();
	gbuffer_bucket_eligible_capacity = 0;
	gbuffer_bucket_eligible_words.clear();
	dummy_buffer = RID();
	dummy_vis_tex = RID();
	dummy_bucket_tex = RID();
	resolve_stats_buffer = RID();
	for (uint32_t i = 0; i < 3u; i++) {
		resolve_stats_ring[i] = RID();
		resolve_stats_pending[i] = false;
	}
	resolve_stats_ring_cursor = 0;
	diced_patches_buffer = RID();
	voxel_bricks_buffer = RID();
	classify_version = RID();
	init_indirect_pipeline = RID();
	classify_pipeline = RID();
	material_depth_version = RID();
	material_depth_pipelines.clear();
	material_depth_initialized = false;
	material_depth_failed = false;
	material_bucket_written = false;
	buckets.clear();
	bucket_map.clear();
	initialized = false;
	failed = false;
	// GodotNext: nextgeo_shading_bins (#158)
	shading_bucket_bins.clear();
	shading_bucket_bins_buffer = RID();
	shading_bin_state_buffer = RID();
	shading_args_buffer = RID();
	shading_bin_capacity = 0;
	shading_pixel_buffer = RID();
	shading_pixel_capacity = 0;
	binning_version = RID();
	for (RID &pipeline : binning_pipelines) {
		pipeline = RID();
	}
	binning_initialized = false;
	binning_failed = false;
	binned = false;
}

} // namespace RendererSceneRenderImplementation
