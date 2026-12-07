/**************************************************************************/
/*  local_exposure.cpp                                                    */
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

#include "local_exposure.h"

#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererRD;

#define RB_SCOPE_LOCAL_EXPOSURE SNAME("LocalExposure")

LocalExposure::LocalExposure() {
	Vector<String> modes;
	modes.push_back("\n#define MODE_SPLAT\n");
	modes.push_back("\n#define MODE_BLUR_X\n");
	modes.push_back("\n#define MODE_BLUR_Y\n");
	modes.push_back("\n#define MODE_BLUR_Z\n");

	shader.initialize(modes);
	shader_version = shader.version_create();

	RD *rd = RD::get_singleton();
	for (int i = 0; i < MODE_MAX; i++) {
		pipelines[i] = rd->compute_pipeline_create(shader.version_get_shader(shader_version, i));
	}
}

LocalExposure::~LocalExposure() {
	RD *rd = RD::get_singleton();
	for (int i = 0; i < MODE_MAX; i++) {
		if (pipelines[i].is_valid()) {
			rd->free_rid(pipelines[i]);
		}
	}
	shader.version_free(shader_version);
}

RID LocalExposure::process(const Parameters &p_params) {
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

	const StringName grid_0_name("grid_0");
	const StringName grid_1_name("grid_1");

	if (!p_params.render_buffers->has_texture(RB_SCOPE_LOCAL_EXPOSURE, grid_0_name)) {
		RD::TextureFormat tf;
		tf.texture_type = RD::TEXTURE_TYPE_3D;
		tf.format = RD::DATA_FORMAT_R16G16_SFLOAT;
		tf.width = NEXTGI_LOCAL_EXPOSURE_GRID_X;
		tf.height = NEXTGI_LOCAL_EXPOSURE_GRID_Y;
		tf.depth = NEXTGI_LOCAL_EXPOSURE_GRID_Z;
		tf.array_layers = 1;
		tf.mipmaps = 1;
		tf.samples = RD::TEXTURE_SAMPLES_1;
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
		p_params.render_buffers->create_texture_from_format(RB_SCOPE_LOCAL_EXPOSURE, grid_0_name, tf);
		p_params.render_buffers->create_texture_from_format(RB_SCOPE_LOCAL_EXPOSURE, grid_1_name, tf);
	}

	const RID grid_0 = p_params.render_buffers->get_texture(RB_SCOPE_LOCAL_EXPOSURE, grid_0_name);
	const RID grid_1 = p_params.render_buffers->get_texture(RB_SCOPE_LOCAL_EXPOSURE, grid_1_name);
	const RID linear_sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	const RID nearest_sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	const RID exposure_tex = (p_params.use_auto_exposure && p_params.auto_exposure_texture.is_valid())
			? p_params.auto_exposure_texture
			: texture_storage->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_WHITE);

	PushConstant pc;
	memset(&pc, 0, sizeof(PushConstant));
	pc.color_size[0] = p_params.color_size.width;
	pc.color_size[1] = p_params.color_size.height;
	pc.exposure = p_params.exposure;
	pc.auto_exposure_scale = p_params.auto_exposure_scale;
	pc.luminance_multiplier = p_params.luminance_multiplier;
	pc.blurred_luminance_blend = CLAMP(p_params.blurred_luminance_blend, 0.0f, 1.0f);
	pc.flags = (p_params.use_auto_exposure && p_params.auto_exposure_texture.is_valid()) ? 1u : 0u;

	// Pass 1: Splat log2 luminance into 32x18x16 bilateral grid (one 8x8 workgroup per spatial cell).
	{
		RID s = shader.version_get_shader(shader_version, MODE_SPLAT);
		RD::Uniform u_color(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { linear_sampler, p_params.source_color });
		RD::Uniform u_exp(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, { nearest_sampler, exposure_tex });
		RD::Uniform u_out(RD::UNIFORM_TYPE_IMAGE, 2, { grid_0 });

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_SPLAT]);
		rd->compute_list_bind_uniform_set(cl, uniform_set_cache->get_cache(s, 0, u_color, u_exp, u_out), 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
		rd->compute_list_dispatch(cl, NEXTGI_LOCAL_EXPOSURE_GRID_X, NEXTGI_LOCAL_EXPOSURE_GRID_Y, 1);
		rd->compute_list_end();
	}

	auto run_blur = [&](Mode p_mode, RID p_in, RID p_out) {
		RID s = shader.version_get_shader(shader_version, p_mode);
		RD::Uniform u_in(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, { nearest_sampler, p_in });
		RD::Uniform u_out(RD::UNIFORM_TYPE_IMAGE, 1, { p_out });

		RD::ComputeListID cl = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(cl, pipelines[p_mode]);
		rd->compute_list_bind_uniform_set(cl, uniform_set_cache->get_cache(s, 0, u_in, u_out), 0);
		rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
		rd->compute_list_dispatch_threads(cl, NEXTGI_LOCAL_EXPOSURE_GRID_X, NEXTGI_LOCAL_EXPOSURE_GRID_Y, NEXTGI_LOCAL_EXPOSURE_GRID_Z);
		rd->compute_list_end();
	};

	// Two spatial blur iterations + edge-preserving luminance blur for smooth, halo-free local exposure.
	run_blur(MODE_BLUR_X, grid_0, grid_1);
	run_blur(MODE_BLUR_Y, grid_1, grid_0);
	run_blur(MODE_BLUR_X, grid_0, grid_1);
	run_blur(MODE_BLUR_Y, grid_1, grid_0);
	run_blur(MODE_BLUR_Z, grid_0, grid_1);

	return grid_1;
}
