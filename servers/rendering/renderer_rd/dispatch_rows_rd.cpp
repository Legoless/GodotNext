/**************************************************************************/
/*  dispatch_rows_rd.cpp                                                  */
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

#include "dispatch_rows_rd.h"

#include "core/os/os.h"
#include "core/string/print_string.h"

namespace RendererRD {

uint32_t DispatchRows::parse_row_groups(const String &p_value) {
	const String value = p_value.strip_edges();
	if (!value.is_valid_int()) {
		return 0u;
	}
	const int64_t requested = value.to_int();
	return (requested >= 1 && requested <= int64_t(MAX_GROUPS_PER_DIMENSION)) ? uint32_t(requested) : 0u;
}

static uint32_t _dispatch_rows_read_row_groups() {
#ifdef DEBUG_ENABLED
	const String value = OS::get_singleton() != nullptr ? OS::get_singleton()->get_environment("GODOT_DEV_DISPATCH_ROW_GROUPS").strip_edges() : String();
	if (!value.is_empty()) {
		const uint32_t requested = DispatchRows::parse_row_groups(value);
		if (requested > 0u) {
			// Rows stop at 65,535: a longer direct dispatch fails in dispatch(), and indirect arguments written by
			// dispatch_rows_args() cap Y there, so their last groups do not run.
			print_line(vformat("GODOT_DEV_DISPATCH_ROW_GROUPS is set: long compute dispatches run as rows of %d groups, so a dispatch can have at most %d groups.", requested, int64_t(requested) * int64_t(DispatchRows::MAX_GROUPS_PER_DIMENSION)));
			return requested;
		}
		WARN_PRINT(vformat("GODOT_DEV_DISPATCH_ROW_GROUPS=%s is not a whole number from 1 to 65535; it is ignored.", value));
	}
#endif
	return DispatchRows::DEFAULT_ROW_GROUPS;
}

uint32_t DispatchRows::row_groups() {
	static const uint32_t row = _dispatch_rows_read_row_groups();
	return row;
}

String DispatchRows::glsl_define() {
	return vformat("\n#define DISPATCH_ROW_GROUPS %du\n", row_groups());
}

bool DispatchRows::dispatch(RenderingDevice *p_rd, RenderingDevice::ComputeListID p_list, uint32_t p_groups, uint32_t p_z) {
	ERR_FAIL_NULL_V(p_rd, false);
	if (p_groups == 0u || p_z == 0u) {
		return true;
	}
	const uint32_t row = row_groups();
	const uint32_t rows = groups_y(p_groups, row);
	ERR_FAIL_COND_V_MSG(uint64_t(rows) > p_rd->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y), false,
			vformat("%d compute groups in rows of %d exceed the device's limit of groups in Y.", p_groups, row));
	p_rd->compute_list_dispatch(p_list, groups_x(p_groups, row), rows, p_z);
	return true;
}

} // namespace RendererRD
