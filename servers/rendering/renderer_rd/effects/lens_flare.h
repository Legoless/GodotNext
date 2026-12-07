/**************************************************************************/
/*  lens_flare.h                                                          */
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

#pragma once

#include "servers/rendering/renderer_rd/shaders/effects/lens_flare.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"

namespace RendererRD {

class LensFlare {
private:
	enum Mode {
		MODE_GHOSTS,
		MODE_BLUR_H,
		MODE_BLUR_V,
		MODE_MAX
	};

	struct PushConstant {
		int32_t flare_size[2];
		float threshold;
		float bokeh_size;
		float dispersal;
		float halo_width;
		float exposure;
		float auto_exposure_scale;
		float luminance_multiplier;
		float luminance_cap;
		uint32_t flags;
		int32_t ghost_count;
		float tint[4];
	};

	LensFlareShaderRD shader;
	RID shader_version;
	RID pipelines[MODE_MAX];

public:
	struct Parameters {
		Ref<RenderSceneBuffersRD> render_buffers;
		RID source_color;
		RID auto_exposure_texture;
		Size2i color_size;
		uint32_t view = 0;
		float threshold = 8.0f;
		float bokeh_size = 3.0f;
		float dispersal = 0.35f;
		float halo_width = 0.45f;
		int ghost_count = 6;
		Color tint = Color(1.0f, 1.0f, 1.0f, 1.0f);
		float exposure = 1.0f;
		float auto_exposure_scale = 0.4f;
		float luminance_multiplier = 1.0f;
		float luminance_cap = 24.0f;
		bool use_auto_exposure = false;
	};

	LensFlare();
	~LensFlare();

	// Processes view p_params.view and returns the full (layered if multiview) flare texture RID.
	RID process(const Parameters &p_params);
};

} // namespace RendererRD
