/**************************************************************************/
/*  dispatch_rows_rd.h                                                    */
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

// GodotNext: d3d12_dispatch_rows (#330). Direct3D 12 takes at most 65,535 thread groups per dispatch dimension
// (D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION, also the minimum Vulkan guarantees), while Vulkan on NVIDIA and
// Metal take far more. A one-dimensional list of G groups therefore runs as rows of R = row_groups() groups:
// X = min(G, R), Y = ceil(G / R) (1 when G is 0), and group (x, y) takes flat group y * R + x. R is fixed, so no shader
// needs X: Direct3D 12 does not set gl_NumWorkGroups for indirect dispatches. shaders/dispatch_rows_inc.glsl is the
// GLSL copy, and every ShaderRD that includes it adds glsl_define() to its defines.

#include "core/string/ustring.h"
#include "servers/rendering/rendering_device.h"

#include <cstdint>

namespace RendererRD {

struct DispatchRows {
	// NEXTGEO_SW_DISPATCH_WIDTH in raster_features_inc.glsl uses the same width.
	static constexpr uint32_t DEFAULT_ROW_GROUPS = 32768u;
	static constexpr uint32_t MAX_GROUPS_PER_DIMENSION = 65535u;

	// p_row is at least 1.
	static constexpr uint32_t groups_x(uint32_t p_groups, uint32_t p_row) {
		return p_groups < p_row ? p_groups : p_row;
	}
	static constexpr uint32_t groups_y(uint32_t p_groups, uint32_t p_row) {
		return p_groups == 0u ? 1u : (p_groups - 1u) / p_row + 1u;
	}

	// A GODOT_DEV_DISPATCH_ROW_GROUPS value: a whole number from 1 to 65,535, otherwise 0.
	static uint32_t parse_row_groups(const String &p_value);
	// R: DEFAULT_ROW_GROUPS. Builds with DEBUG_ENABLED read GODOT_DEV_DISPATCH_ROW_GROUPS once instead, so devices with a
	// large limit run several rows too.
	static uint32_t row_groups();
	// "#define DISPATCH_ROW_GROUPS <R>u", for the defines of every ShaderRD whose shader includes dispatch_rows_inc.glsl.
	static String glsl_define();
	// Dispatches p_groups x p_z groups as rows of row_groups(), and nothing for 0 groups. Fails with an error when the
	// rows exceed LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y, which only a small debug row width can reach.
	static bool dispatch(RenderingDevice *p_rd, RenderingDevice::ComputeListID p_list, uint32_t p_groups, uint32_t p_z = 1u);
};

} // namespace RendererRD
