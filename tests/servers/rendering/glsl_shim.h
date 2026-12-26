/**************************************************************************/
/*  glsl_shim.h                                                           */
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

#include "core/math/math_funcs.h"
#include "core/math/projection.h"

// The part of GLSL that some shader includes use, as C++. A unit test that includes such a file inside this namespace
// runs the shader's own code, so no copy of it can differ:
//   namespace GLSL {
//   // The uniforms and functions the file expects.
//   #include "servers/.../some_inc.glsl"
//   } // namespace GLSL
// Everything is in one namespace, because GLSL's functions share their names with those of the C library. Literals are
// doubles in C++, so scalar parameters are doubles and results are floats.
namespace GLSL {

using uint = uint32_t;

struct bvec2 {
	bool x, y;
};

struct ivec2 {
	int x, y;

	explicit ivec2(int p_value = 0) :
			x(p_value), y(p_value) {}
	ivec2(int p_x, int p_y) :
			x(p_x), y(p_y) {}
	explicit ivec2(const struct vec2 &p_v);

	ivec2 operator+(const ivec2 &p_v) const { return ivec2(x + p_v.x, y + p_v.y); }
	ivec2 operator-(const ivec2 &p_v) const { return ivec2(x - p_v.x, y - p_v.y); }
	ivec2 operator+(int p_value) const { return ivec2(x + p_value, y + p_value); }
	ivec2 operator-(int p_value) const { return ivec2(x - p_value, y - p_value); }
	ivec2 operator*(int p_value) const { return ivec2(x * p_value, y * p_value); }
	ivec2 operator&(const ivec2 &p_v) const { return ivec2(x & p_v.x, y & p_v.y); }
	bool operator==(const ivec2 &p_v) const { return x == p_v.x && y == p_v.y; }
};

struct uvec2 {
	uint x, y;

	uvec2(uint p_x, uint p_y) :
			x(p_x), y(p_y) {}
};

struct vec2 {
	float x, y;

	explicit vec2(double p_value = 0.0) :
			x(p_value), y(p_value) {}
	vec2(double p_x, double p_y) :
			x(p_x), y(p_y) {}
	explicit vec2(const ivec2 &p_v) :
			x(p_v.x), y(p_v.y) {}

	vec2 operator+(const vec2 &p_v) const { return vec2(x + p_v.x, y + p_v.y); }
	vec2 operator+(double p_value) const { return vec2(x + p_value, y + p_value); }
	vec2 operator-(const vec2 &p_v) const { return vec2(x - p_v.x, y - p_v.y); }
	vec2 operator-(double p_value) const { return vec2(x - p_value, y - p_value); }
	vec2 operator*(const vec2 &p_v) const { return vec2(x * p_v.x, y * p_v.y); }
	vec2 operator*(double p_value) const { return vec2(x * p_value, y * p_value); }
	vec2 operator/(const vec2 &p_v) const { return vec2(x / p_v.x, y / p_v.y); }
	vec2 operator/(double p_value) const { return vec2(x / p_value, y / p_value); }
};

inline ivec2::ivec2(const vec2 &p_v) :
		x(p_v.x), y(p_v.y) {}
inline vec2 operator+(double p_value, const vec2 &p_v) {
	return p_v + p_value;
}
inline vec2 operator*(double p_value, const vec2 &p_v) {
	return p_v * p_value;
}

struct vec3 {
	float x, y, z;

	explicit vec3(double p_value = 0.0) :
			x(p_value), y(p_value), z(p_value) {}
	vec3(double p_x, double p_y, double p_z) :
			x(p_x), y(p_y), z(p_z) {}
	vec3(const vec2 &p_xy, double p_z) :
			x(p_xy.x), y(p_xy.y), z(p_z) {}
	explicit vec3(const Vector3 &p_v) :
			x(p_v.x), y(p_v.y), z(p_v.z) {}
	explicit operator Vector3() const { return Vector3(x, y, z); }

	vec3 operator+(const vec3 &p_v) const { return vec3(x + p_v.x, y + p_v.y, z + p_v.z); }
	vec3 operator-(const vec3 &p_v) const { return vec3(x - p_v.x, y - p_v.y, z - p_v.z); }
	vec3 operator-(double p_value) const { return vec3(x - p_value, y - p_value, z - p_value); }
	vec3 operator-() const { return vec3(-x, -y, -z); }
	vec3 operator*(const vec3 &p_v) const { return vec3(x * p_v.x, y * p_v.y, z * p_v.z); }
	vec3 operator*(double p_value) const { return vec3(x * p_value, y * p_value, z * p_value); }
	vec3 operator/(double p_value) const { return vec3(x / p_value, y / p_value, z / p_value); }
	vec3 &operator+=(const vec3 &p_v) { return *this = *this + p_v; }
};

inline vec3 operator*(double p_value, const vec3 &p_v) {
	return p_v * p_value;
}

struct vec4 {
	union {
		struct {
			float x, y, z, w;
		};
		struct {
			float r, g, b, a;
		};
		float data[4];
		vec2 xy;
		vec3 xyz;
		vec3 rgb;
	};

	explicit vec4(double p_value = 0.0) :
			data{ float(p_value), float(p_value), float(p_value), float(p_value) } {}
	vec4(double p_x, double p_y, double p_z, double p_w) :
			data{ float(p_x), float(p_y), float(p_z), float(p_w) } {}
	vec4(const vec2 &p_xy, double p_z, double p_w) :
			data{ p_xy.x, p_xy.y, float(p_z), float(p_w) } {}
	vec4(const vec3 &p_xyz, double p_w) :
			data{ p_xyz.x, p_xyz.y, p_xyz.z, float(p_w) } {}

	float operator[](int p_index) const { return data[p_index]; }
};

struct mat3 {
	vec3 columns[3];

	vec3 operator*(const vec3 &p_v) const { return columns[0] * p_v.x + columns[1] * p_v.y + columns[2] * p_v.z; }
};

struct mat4 {
	Projection projection;

	vec4 operator[](int p_column) const {
		const Vector4 &column = projection.columns[p_column];
		return vec4(column.x, column.y, column.z, column.w);
	}
	vec4 operator*(const vec4 &p_v) const {
		const Vector4 v = projection.xform(Vector4(p_v.x, p_v.y, p_v.z, p_v.w));
		return vec4(v.x, v.y, v.z, v.w);
	}
};

struct sampler2D {
	const float *data = nullptr;
	ivec2 size;
};

inline vec4 texelFetch(const sampler2D &p_texture, const ivec2 &p_texel, int p_lod) {
	return vec4(p_texture.data[p_texel.y * p_texture.size.x + p_texel.x], 0.0, 0.0, 1.0);
}

inline float abs(double p_x) {
	return Math::abs(p_x);
}
inline float sqrt(double p_x) {
	return Math::sqrt(p_x);
}
inline float pow(double p_x, double p_exponent) {
	return Math::pow(p_x, p_exponent);
}
inline float exp(double p_x) {
	return Math::exp(p_x);
}
inline float sin(double p_x) {
	return Math::sin(p_x);
}
inline float cos(double p_x) {
	return Math::cos(p_x);
}
inline float atan(double p_y, double p_x) {
	return Math::atan2(p_y, p_x);
}
inline float min(double p_x, double p_y) {
	return MIN(p_x, p_y);
}
inline float sign(double p_x) {
	return float((p_x > 0.0) - (p_x < 0.0));
}
inline float max(double p_x, double p_y) {
	return MAX(p_x, p_y);
}
inline float clamp(double p_x, double p_min, double p_max) {
	return CLAMP(p_x, p_min, p_max);
}
inline float mix(double p_x, double p_y, double p_weight) {
	return p_x * (1.0 - p_weight) + p_y * p_weight;
}
inline int min(int p_x, int p_y) {
	return MIN(p_x, p_y);
}
inline uint min(uint p_x, uint p_y) {
	return MIN(p_x, p_y);
}
inline int max(int p_x, int p_y) {
	return MAX(p_x, p_y);
}
inline uint max(uint p_x, uint p_y) {
	return MAX(p_x, p_y);
}
inline uint bitCount(uint p_bits) {
	uint count = 0;
	for (; p_bits != 0; p_bits &= p_bits - 1) {
		count++;
	}
	return count;
}

inline ivec2 min(const ivec2 &p_a, const ivec2 &p_b) {
	return ivec2(MIN(p_a.x, p_b.x), MIN(p_a.y, p_b.y));
}
inline ivec2 clamp(const ivec2 &p_v, const ivec2 &p_min, const ivec2 &p_max) {
	return ivec2(CLAMP(p_v.x, p_min.x, p_max.x), CLAMP(p_v.y, p_min.y, p_max.y));
}
inline bvec2 lessThan(const ivec2 &p_a, const ivec2 &p_b) {
	return { p_a.x < p_b.x, p_a.y < p_b.y };
}
inline bvec2 greaterThanEqual(const ivec2 &p_a, const ivec2 &p_b) {
	return { p_a.x >= p_b.x, p_a.y >= p_b.y };
}
inline bool all(const bvec2 &p_v) {
	return p_v.x && p_v.y;
}

inline float dot(const vec2 &p_a, const vec2 &p_b) {
	return p_a.x * p_b.x + p_a.y * p_b.y;
}
inline float length(const vec2 &p_v) {
	return sqrt(dot(p_v, p_v));
}
inline vec2 mix(const vec2 &p_a, const vec2 &p_b, double p_weight) {
	return p_a * (1.0 - p_weight) + p_b * p_weight;
}
inline vec2 floor(const vec2 &p_v) {
	return vec2(Math::floor(p_v.x), Math::floor(p_v.y));
}
inline vec2 fract(const vec2 &p_v) {
	return vec2(p_v.x - Math::floor(p_v.x), p_v.y - Math::floor(p_v.y));
}
inline vec2 round(const vec2 &p_v) {
	return vec2(Math::round(p_v.x), Math::round(p_v.y));
}
inline vec2 max(const vec2 &p_v, double p_value) {
	return vec2(max(p_v.x, p_value), max(p_v.y, p_value));
}
inline vec2 max(const vec2 &p_a, const vec2 &p_b) {
	return vec2(max(p_a.x, p_b.x), max(p_a.y, p_b.y));
}
inline vec2 clamp(const vec2 &p_v, const vec2 &p_min, const vec2 &p_max) {
	return vec2(clamp(p_v.x, p_min.x, p_max.x), clamp(p_v.y, p_min.y, p_max.y));
}
inline vec2 clamp(const vec2 &p_v, double p_min, double p_max) {
	return vec2(clamp(p_v.x, p_min, p_max), clamp(p_v.y, p_min, p_max));
}
inline vec2 pow(const vec2 &p_v, const vec2 &p_exponent) {
	return vec2(Math::pow(p_v.x, p_exponent.x), Math::pow(p_v.y, p_exponent.y));
}

inline float dot(const vec3 &p_a, const vec3 &p_b) {
	return p_a.x * p_b.x + p_a.y * p_b.y + p_a.z * p_b.z;
}
inline float length(const vec3 &p_v) {
	return sqrt(dot(p_v, p_v));
}
inline vec3 normalize(const vec3 &p_v) {
	return p_v / length(p_v);
}
inline vec3 cross(const vec3 &p_a, const vec3 &p_b) {
	return vec3(p_a.y * p_b.z - p_a.z * p_b.y, p_a.z * p_b.x - p_a.x * p_b.z, p_a.x * p_b.y - p_a.y * p_b.x);
}
inline vec3 abs(const vec3 &p_v) {
	return vec3(abs(p_v.x), abs(p_v.y), abs(p_v.z));
}
inline vec3 sqrt(const vec3 &p_v) {
	return vec3(sqrt(p_v.x), sqrt(p_v.y), sqrt(p_v.z));
}
inline vec3 min(const vec3 &p_a, const vec3 &p_b) {
	return vec3(min(p_a.x, p_b.x), min(p_a.y, p_b.y), min(p_a.z, p_b.z));
}
inline vec3 max(const vec3 &p_a, const vec3 &p_b) {
	return vec3(max(p_a.x, p_b.x), max(p_a.y, p_b.y), max(p_a.z, p_b.z));
}
inline vec3 clamp(const vec3 &p_v, const vec3 &p_min, const vec3 &p_max) {
	return vec3(clamp(p_v.x, p_min.x, p_max.x), clamp(p_v.y, p_min.y, p_max.y), clamp(p_v.z, p_min.z, p_max.z));
}
inline vec3 mix(const vec3 &p_a, const vec3 &p_b, double p_weight) {
	return p_a * (1.0 - p_weight) + p_b * p_weight;
}

} // namespace GLSL
