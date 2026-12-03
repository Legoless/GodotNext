/**************************************************************************/
/*  dispatch_rows_inc.glsl                                                */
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

// GodotNext: d3d12_dispatch_rows (#330). The GLSL copy of RendererRD::DispatchRows (dispatch_rows_rd.h): change both
// together. Direct3D 12 takes at most 65,535 groups per dispatch dimension, so a one-dimensional list of groups runs as
// rows of DISPATCH_ROW_GROUPS groups, and group (x, y) takes flat group y * DISPATCH_ROW_GROUPS + x. The row width is
// fixed, so nothing reads gl_NumWorkGroups, which Direct3D 12 does not set for indirect dispatches. Compute stages
// only. Include it once per stage, outside any mode #if: glsl_builders.py expands each include once per stage.

#ifndef DISPATCH_ROWS_INC_H
#define DISPATCH_ROWS_INC_H

#ifndef DISPATCH_ROW_GROUPS
#error "DISPATCH_ROW_GROUPS comes from RendererRD::DispatchRows::glsl_define() in the ShaderRD defines."
#endif

// The flat index of this work group.
uint dispatch_rows_group() {
	return gl_WorkGroupID.y * DISPATCH_ROW_GROUPS + gl_WorkGroupID.x;
}

// The X and Y group counts of an indirect dispatch of p_groups groups: X is DISPATCH_ROW_GROUPS whenever Y is more
// than 1, and 0 groups give (0, 1).
uvec2 dispatch_rows_args(uint p_groups) {
	uint rows = p_groups == 0u ? 1u : (p_groups - 1u) / DISPATCH_ROW_GROUPS + 1u;
	return uvec2(min(p_groups, DISPATCH_ROW_GROUPS), min(rows, 65535u));
}

#endif // DISPATCH_ROWS_INC_H
