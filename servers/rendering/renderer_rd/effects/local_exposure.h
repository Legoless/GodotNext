/**************************************************************************/
/*  local_exposure.h                                                      */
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

#include "servers/rendering/renderer_rd/effects/post_process_math.h"
#include "servers/rendering/renderer_rd/shaders/effects/local_exposure.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"

namespace RendererRD {

class LocalExposure {
private:
	enum Mode {
		MODE_SPLAT,
		MODE_BLUR_X,
		MODE_BLUR_Y,
		MODE_BLUR_Z,
		MODE_MAX
	};

	struct PushConstant {
		int32_t color_size[2];
		float exposure;
		float auto_exposure_scale;
		float luminance_multiplier;
		float blurred_luminance_blend;
		uint32_t flags;
		float pad;
	};

	LocalExposureShaderRD shader;
	RID shader_version;
	RID pipelines[MODE_MAX];

public:
	struct Parameters {
		Ref<RenderSceneBuffersRD> render_buffers;
		RID source_color;
		RID auto_exposure_texture;
		Size2i color_size;
		float exposure = 1.0f;
		float auto_exposure_scale = 0.4f;
		float luminance_multiplier = 1.0f;
		float blurred_luminance_blend = 0.6f;
		bool use_auto_exposure = false;
	};

	LocalExposure();
	~LocalExposure();

	// Builds and blurs the 32x18x16 3D bilateral luminance grid, returning its RID for ToneMapper.
	RID process(const Parameters &p_params);
};

} // namespace RendererRD
