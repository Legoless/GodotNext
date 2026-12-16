/**************************************************************************/
/*  motion_blur.cpp                                                       */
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

#include "motion_blur.h"

#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererRD;

#define RB_SCOPE_MOTION_BLUR SNAME("MotionBlur")

MotionBlur::MotionBlur() {
	Vector<String> modes;
	modes.push_back("\n#define MODE_TILE_MAX\n");
	modes.push_back("\n#define MODE_NEIGHBOR_MAX\n");
	modes.push_back("\n#define MODE_RECONSTRUCT\n");

	shader.initialize(modes);
	shader_version = shader.version_create();

	RD *rd = RD::get_singleton();
	for (int i = 0; i < MODE_MAX; i++) {
		pipelines[i] = rd->compute_pipeline_create(shader.version_get_shader(shader_version, i));
	}
}

MotionBlur::~MotionBlur() {
	RD *rd = RD::get_singleton();
	for (int i = 0; i < MODE_MAX; i++) {
		if (pipelines[i].is_valid()) {
			rd->free_rid(pipelines[i]);
		}
	}
	shader.version_free(shader_version);
}

void MotionBlur::process(const Parameters &p_params) {
	ERR_FAIL_COND(p_params.render_buffers.is_null());
	ERR_FAIL_COND(p_params.source_color.is_null() || p_params.dest_color.is_null());
	ERR_FAIL_COND(p_params.depth.is_null() || p_params.velocity.is_null());

	RD *rd = RD::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	MaterialStorage *material_storage = MaterialStorage::get_singleton();
	ERR_FAIL_NULL(rd);
	ERR_FAIL_NULL(uniform_set_cache);
	ERR_FAIL_NULL(material_storage);

	const float max_uv = nextgi_motion_blur_max_uv(p_params.max_percent);
	const int tile_px = nextgi_motion_blur_tile_extent(p_params.color_size.width, max_uv);
	const Size2i tile_size = nextgi_motion_blur_tile_grid(p_params.color_size, tile_px);
	const uint32_t view_count = p_params.render_buffers->get_view_count();
	const StringName tile_max_name("tile_max");
	const StringName neighbor_max_name("neighbor_max");

	if (p_params.view == 0) {
		bool need_recreate = !p_params.render_buffers->has_texture(RB_SCOPE_MOTION_BLUR, tile_max_name);
		if (!need_recreate) {
			const RD::TextureFormat tf = p_params.render_buffers->get_texture_format(RB_SCOPE_MOTION_BLUR, tile_max_name);
			if (int(tf.width) != tile_size.width || int(tf.height) != tile_size.height || tf.array_layers != view_count) {
				need_recreate = true;
			}
		}
		if (need_recreate) {
			p_params.render_buffers->clear_context(RB_SCOPE_MOTION_BLUR);
			const uint32_t usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
			p_params.render_buffers->create_texture(RB_SCOPE_MOTION_BLUR, tile_max_name, RD::DATA_FORMAT_R16G16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1, tile_size, view_count);
			p_params.render_buffers->create_texture(RB_SCOPE_MOTION_BLUR, neighbor_max_name, RD::DATA_FORMAT_R16G16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1, tile_size, view_count);
		}
	}

	const RID tile_max = p_params.render_buffers->get_texture_slice(RB_SCOPE_MOTION_BLUR, tile_max_name, p_params.view, 0);
	const RID neighbor_max = p_params.render_buffers->get_texture_slice(RB_SCOPE_MOTION_BLUR, neighbor_max_name, p_params.view, 0);

	const RID linear_sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	const RID nearest_sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);

	PushConstant pc;
	memset(&pc, 0, sizeof(PushConstant));
	pc.color_size[0] = p_params.color_size.width;
	pc.color_size[1] = p_params.color_size.height;
	pc.tile_size[0] = tile_size.width;
	pc.tile_size[1] = tile_size.height;
	pc.velocity_scale = nextgi_motion_blur_velocity_scale(p_params.amount, p_params.target_fps, p_params.delta_time);
	pc.max_velocity_uv = max_uv;
	pc.tile_px = tile_px;
	pc.z_near = p_params.z_near;
	pc.z_far = p_params.z_far;
	pc.flags = (p_params.is_orthogonal ? 1u : 0u) | (p_params.reset ? 2u : 0u) | (p_params.unfiltered_color.is_valid() ? 4u : 0u);
	pc.frame_index = frame_counter;
	pc.sample_count = CLAMP(p_params.sample_count, 5, 63);

	if (p_params.view == 0) {
		frame_counter++;
	}

	// Pass 1: One 8x8 workgroup finds the maximum pixel speed in each tile.
	{
		RID s = shader.version_get_shader(shader_version, MODE_TILE_MAX);
		RD::Uniform u_vel(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { nearest_sampler, p_params.velocity });
		RD::Uniform u_out(RD::UNIFORM_TYPE_IMAGE, 1, { tile_max });

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_TILE_MAX]);
		rd->compute_list_bind_uniform_set(cl, uniform_set_cache->get_cache(s, 0, u_vel, u_out), 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
		rd->compute_list_dispatch(cl, tile_size.width, tile_size.height, 1);
		rd->compute_list_end();
	}

	// Pass 2: Find the fastest neighboring tile whose motion reaches this tile.
	{
		RID s = shader.version_get_shader(shader_version, MODE_NEIGHBOR_MAX);
		RD::Uniform u_in(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { nearest_sampler, tile_max });
		RD::Uniform u_out(RD::UNIFORM_TYPE_IMAGE, 1, { neighbor_max });

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_NEIGHBOR_MAX]);
		rd->compute_list_bind_uniform_set(cl, uniform_set_cache->get_cache(s, 0, u_in, u_out), 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
		rd->compute_list_dispatch_threads(cl, tile_size.width, tile_size.height, 1);
		rd->compute_list_end();
	}

	// Pass 3: Depth-aware scatter-as-gather reconstruction.
	{
		RID s = shader.version_get_shader(shader_version, MODE_RECONSTRUCT);
		RD::Uniform u_color(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { linear_sampler, p_params.source_color });
		RD::Uniform u_depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, { nearest_sampler, p_params.depth });
		RD::Uniform u_vel(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 2, { nearest_sampler, p_params.velocity });
		RD::Uniform u_nmax(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 3, { nearest_sampler, neighbor_max });
		RD::Uniform u_out(RD::UNIFORM_TYPE_IMAGE, 4, { p_params.dest_color });
		const RID receiver = p_params.unfiltered_color.is_valid() ? p_params.unfiltered_color : p_params.source_color;
		RD::Uniform u_receiver(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 5, { nearest_sampler, receiver });

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_RECONSTRUCT]);
		rd->compute_list_bind_uniform_set(cl, uniform_set_cache->get_cache(s, 0, u_color, u_depth, u_vel, u_nmax, u_out, u_receiver), 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
		rd->compute_list_dispatch_threads(cl, p_params.color_size.width, p_params.color_size.height, 1);
		rd->compute_list_end();
	}
}
