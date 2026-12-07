/**************************************************************************/
/*  lens_flare.cpp                                                        */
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

#include "lens_flare.h"

#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererRD;

#define RB_SCOPE_LENS_FLARE SNAME("LensFlare")

LensFlare::LensFlare() {
	Vector<String> modes;
	modes.push_back("\n#define MODE_GHOSTS\n");
	modes.push_back("\n#define MODE_BLUR_H\n");
	modes.push_back("\n#define MODE_BLUR_V\n");

	shader.initialize(modes);
	shader_version = shader.version_create();

	RD *rd = RD::get_singleton();
	for (int i = 0; i < MODE_MAX; i++) {
		pipelines[i] = rd->compute_pipeline_create(shader.version_get_shader(shader_version, i));
	}
}

LensFlare::~LensFlare() {
	RD *rd = RD::get_singleton();
	for (int i = 0; i < MODE_MAX; i++) {
		if (pipelines[i].is_valid()) {
			rd->free_rid(pipelines[i]);
		}
	}
	shader.version_free(shader_version);
}

RID LensFlare::process(const Parameters &p_params) {
	ERR_FAIL_COND_V(p_params.render_buffers.is_null(), RID());
	ERR_FAIL_COND_V(p_params.source_color.is_null(), RID());

	RD *rd = RD::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	MaterialStorage *material_storage = MaterialStorage::get_singleton();
	TextureStorage *texture_storage = TextureStorage::get_singleton();
	ERR_FAIL_NULL_V(rd, RID());
	ERR_FAIL_NULL_V(uniform_set_cache, RID());
	ERR_FAIL_NULL_V(material_storage, RID());
	ERR_FAIL_NULL_V(texture_storage, RID());

	const Size2i flare_size(MAX(p_params.color_size.width / 4, 1), MAX(p_params.color_size.height / 4, 1));
	const uint32_t view_count = p_params.render_buffers->get_view_count();
	const StringName flare_0_name("flare_0");
	const StringName flare_1_name("flare_1");

	if (p_params.view == 0) {
		bool need_recreate = !p_params.render_buffers->has_texture(RB_SCOPE_LENS_FLARE, flare_0_name);
		if (!need_recreate) {
			const RD::TextureFormat tf = p_params.render_buffers->get_texture_format(RB_SCOPE_LENS_FLARE, flare_0_name);
			if (int(tf.width) != flare_size.width || int(tf.height) != flare_size.height || tf.array_layers != view_count) {
				need_recreate = true;
			}
		}
		if (need_recreate) {
			p_params.render_buffers->clear_context(RB_SCOPE_LENS_FLARE);
			const uint32_t usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
			p_params.render_buffers->create_texture(RB_SCOPE_LENS_FLARE, flare_0_name, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1, flare_size, view_count);
			p_params.render_buffers->create_texture(RB_SCOPE_LENS_FLARE, flare_1_name, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1, flare_size, view_count);
		}
	}

	const RID flare_0_slice = p_params.render_buffers->get_texture_slice(RB_SCOPE_LENS_FLARE, flare_0_name, p_params.view, 0);
	const RID flare_1_slice = p_params.render_buffers->get_texture_slice(RB_SCOPE_LENS_FLARE, flare_1_name, p_params.view, 0);
	const RID linear_sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	const RID nearest_sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	const RID exposure_tex = (p_params.use_auto_exposure && p_params.auto_exposure_texture.is_valid())
			? p_params.auto_exposure_texture
			: texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_WHITE);

	PushConstant pc;
	memset(&pc, 0, sizeof(PushConstant));
	pc.flare_size[0] = flare_size.width;
	pc.flare_size[1] = flare_size.height;
	pc.threshold = MAX(p_params.threshold, 0.0f);
	pc.bokeh_size = CLAMP(p_params.bokeh_size, 0.25f, 16.0f);
	pc.dispersal = CLAMP(p_params.dispersal, 0.05f, 1.5f);
	pc.halo_width = CLAMP(p_params.halo_width, 0.0f, 1.0f);
	pc.exposure = p_params.exposure;
	pc.auto_exposure_scale = p_params.auto_exposure_scale;
	pc.luminance_multiplier = p_params.luminance_multiplier;
	pc.luminance_cap = MAX(p_params.luminance_cap, 1.0f);
	pc.flags = (p_params.use_auto_exposure && p_params.auto_exposure_texture.is_valid()) ? 1u : 0u;
	pc.ghost_count = CLAMP(p_params.ghost_count, 1, 8);
	pc.tint[0] = p_params.tint.r;
	pc.tint[1] = p_params.tint.g;
	pc.tint[2] = p_params.tint.b;
	pc.tint[3] = p_params.tint.a;

	// Pass 1: Threshold + chromatic radial ghosts + halo -> flare_0.
	{
		RID s = shader.version_get_shader(shader_version, MODE_GHOSTS);
		RD::Uniform u_color(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { linear_sampler, p_params.source_color });
		RD::Uniform u_exp(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, { nearest_sampler, exposure_tex });
		RD::Uniform u_out(RD::UNIFORM_TYPE_IMAGE, 2, { flare_0_slice });

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_GHOSTS]);
		rd->compute_list_bind_uniform_set(cl, uniform_set_cache->get_cache(s, 0, u_color, u_exp, u_out), 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
		rd->compute_list_dispatch_threads(cl, flare_size.width, flare_size.height, 1);
		rd->compute_list_end();
	}

	// Pass 2: Separable horizontal blur flare_0 -> flare_1.
	{
		RID s = shader.version_get_shader(shader_version, MODE_BLUR_H);
		RD::Uniform u_in(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { linear_sampler, flare_0_slice });
		RD::Uniform u_out(RD::UNIFORM_TYPE_IMAGE, 1, { flare_1_slice });

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_BLUR_H]);
		rd->compute_list_bind_uniform_set(cl, uniform_set_cache->get_cache(s, 0, u_in, u_out), 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
		rd->compute_list_dispatch_threads(cl, flare_size.width, flare_size.height, 1);
		rd->compute_list_end();
	}

	// Pass 3: Separable vertical blur flare_1 -> flare_0.
	{
		RID s = shader.version_get_shader(shader_version, MODE_BLUR_V);
		RD::Uniform u_in(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { linear_sampler, flare_1_slice });
		RD::Uniform u_out(RD::UNIFORM_TYPE_IMAGE, 1, { flare_0_slice });

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_BLUR_V]);
		rd->compute_list_bind_uniform_set(cl, uniform_set_cache->get_cache(s, 0, u_in, u_out), 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
		rd->compute_list_dispatch_threads(cl, flare_size.width, flare_size.height, 1);
		rd->compute_list_end();
	}

	return p_params.render_buffers->get_texture(RB_SCOPE_LENS_FLARE, flare_0_name);
}
