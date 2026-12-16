/**************************************************************************/
/*  motion_blur.h                                                         */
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
#include "servers/rendering/renderer_rd/shaders/effects/motion_blur.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"

namespace RendererRD {

class MotionBlur {
private:
	enum Mode {
		MODE_TILE_MAX,
		MODE_NEIGHBOR_MAX,
		MODE_RECONSTRUCT,
		MODE_MAX
	};

	struct PushConstant {
		int32_t color_size[2];
		int32_t tile_size[2];
		float velocity_scale;
		float max_velocity_uv;
		float z_near;
		float z_far;
		uint32_t flags;
		uint32_t frame_index;
		int32_t sample_count;
		int32_t tile_px;
	};

	MotionBlurShaderRD shader;
	RID shader_version;
	RID pipelines[MODE_MAX];
	uint32_t frame_counter = 0;

public:
	struct Parameters {
		Ref<RenderSceneBuffersRD> render_buffers;
		RID source_color;
		RID unfiltered_color; // Optional native color before temporal reconstruction.
		RID depth;
		RID velocity;
		RID dest_color;
		Size2i color_size;
		uint32_t view = 0;
		float amount = 0.5f;
		float max_percent = 5.0f;
		float target_fps = 30.0f;
		float delta_time = 1.0f / 30.0f;
		float z_near = 0.05f;
		float z_far = 4000.0f;
		bool is_orthogonal = false;
		bool reset = false;
		int sample_count = 13;
	};

	MotionBlur();
	~MotionBlur();

	void process(const Parameters &p_params);
};

} // namespace RendererRD
