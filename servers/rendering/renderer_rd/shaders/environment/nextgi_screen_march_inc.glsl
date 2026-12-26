// GodotNext: nextgi_view_math. Not a standalone shader.
//
// The march of the Hi-Z screen trace (nextgi_screen_trace_inc.glsl), in a file
// of its own so the unit tests run it. The includer includes
// nextgi_view_inc.glsl first and defines NEXTGI_SCREEN_HIZ_TEX as the
// sampler2D name of the depth pyramid: every texel of a level holds the
// nearest depth (reverse Z: the largest) of the pixels it covers.

#ifndef NEXTGI_SCREEN_MARCH_INC_GLSL
#define NEXTGI_SCREEN_MARCH_INC_GLSL

// Pyramid cells a ray looks at, at most. In a view of layered rock a ray needs
// about 35 to reach a surface or the edge of the screen, and 9 of 10 end within
// this many. The rest hand over where they are.
const int NEXTGI_SCREEN_MARCH_STEPS = 64;

// How far behind the depth buffer a ray may pass and still hit it, as a share
// of the distance from the camera. Farther behind, the screen cannot tell what
// the ray meets.
const float NEXTGI_SCREEN_THICKNESS = 0.1;

struct NextGIScreenMarch {
	bool hit;
	vec2 uv; // The hit on screen.
	vec3 end; // The hit, or the last point the march saw in front of the depth buffer.
};

// The point of the segment that projects to the share t of its length on
// screen: even steps on screen are uneven along the ray under perspective.
// w0 and w1 are the clip-space w of the two ends.
vec3 nextgi_screen_march_point(vec3 start, vec3 end, float w0, float w1, float t) {
	return mix(start, end, t * w0 / mix(w1, w0, t));
}

// The slope of the depth across a pixel along one axis, from the steps to its
// two neighbors: the smaller one, and none at a ridge, a hollow or an edge.
float nextgi_screen_march_slope(float before, float after) {
	return before * after > 0.0 ? (abs(before) < abs(after) ? before : after) : 0.0;
}

// The depth of the surface in a pixel at a position on screen, in pixels, that
// lies in it, from the depth stored for the pixel's center. Depth is linear on screen across a plane, so a plane gets its own
// depth there and not the pixel center's, which a grazing ray would hit. What
// is only a pixel wide keeps its full width.
float nextgi_screen_march_depth(ivec2 texel, float depth, vec2 position, ivec2 last) {
	float left = depth - texelFetch(NEXTGI_SCREEN_HIZ_TEX, ivec2(max(texel.x - 1, 0), texel.y), 0).r;
	float right = texelFetch(NEXTGI_SCREEN_HIZ_TEX, ivec2(min(texel.x + 1, last.x), texel.y), 0).r - depth;
	float above = depth - texelFetch(NEXTGI_SCREEN_HIZ_TEX, ivec2(texel.x, max(texel.y - 1, 0)), 0).r;
	float below = texelFetch(NEXTGI_SCREEN_HIZ_TEX, ivec2(texel.x, min(texel.y + 1, last.y)), 0).r - depth;
	vec2 offset = position - vec2(texel) - 0.5;
	return depth + nextgi_screen_march_slope(left, right) * offset.x + nextgi_screen_march_slope(above, below) * offset.y;
}

// Marches the segment from start to end through the depth pyramid. It skips a
// cell only when the ray stays in front of everything in it, and looks one
// level finer otherwise, so it passes over nothing the depth buffer shows. It
// ends at the first pixel where the ray is behind the depth buffer (a hit up to
// the thickness, else the screen cannot tell), at the edge of the screen, at
// the end of the segment or after its last step. Everything up to the returned
// end of a miss was seen to be free.
NextGIScreenMarch nextgi_screen_march(mat4 view_proj, mat4 inv_view_proj, vec3 camera, vec2 screen_size, float max_mip, vec3 start, vec3 end) {
	NextGIScreenMarch march;
	march.hit = false;
	march.uv = vec2(0.0);
	march.end = start;
	// A segment that passes behind the camera is clipped where it crosses the
	// camera plane; marching it on the start pixel finds false hits.
	const float min_w = 1e-3;
	float w0 = (view_proj * vec4(start, 1.0)).w;
	float w1 = (view_proj * vec4(end, 1.0)).w;
	if (!(w0 > min_w)) {
		return march;
	}
	if (!(w1 > min_w)) {
		end = mix(start, end, (w0 - min_w) / (w0 - w1));
		// Its own w: far from the world's origin the point is not exact enough to have min_w, or to be in front of the
		// camera at all. The world trace then does the whole ray.
		w1 = (view_proj * vec4(end, 1.0)).w;
		if (!(w1 > 0.0)) {
			return march;
		}
	}
	vec2 screen = max(screen_size, vec2(1.0));
	vec3 start_uv = nextgi_view_project(view_proj, start);
	vec3 end_uv = nextgi_view_project(view_proj, end);
	vec2 position0 = vec2(start_uv.x, start_uv.y) * screen;
	if (position0.x < 0.0 || position0.y < 0.0 || position0.x > screen.x || position0.y > screen.y) {
		return march;
	}
	vec2 delta = vec2(end_uv.x, end_uv.y) * screen - position0;
	// Then at the edge of the screen, where the end is projected again: far
	// outside the screen its position is not exact enough to step pixels with.
	vec2 edge = vec2(delta.x < 0.0 ? 0.0 : screen.x, delta.y < 0.0 ? 0.0 : screen.y) - position0;
	float on_screen = min(abs(delta.x) > abs(edge.x) ? edge.x / delta.x : 1.0, abs(delta.y) > abs(edge.y) ? edge.y / delta.y : 1.0);
	if (!(on_screen > 0.0)) {
		return march;
	}
	if (on_screen < 1.0) {
		end = nextgi_screen_march_point(start, end, w0, w1, on_screen);
		w1 = (view_proj * vec4(end, 1.0)).w;
		if (!(w1 > 0.0)) {
			return march;
		}
		end_uv = nextgi_view_project(view_proj, end);
		delta = vec2(end_uv.x, end_uv.y) * screen - position0;
	}
	float pixels = max(abs(delta.x), abs(delta.y));
	if (!(pixels >= 2.0)) {
		return march;
	}
	vec2 inv_delta = vec2(1.0 / (abs(delta.x) > 1e-6 ? delta.x : 1e-6), 1.0 / (abs(delta.y) > 1e-6 ? delta.y : 1e-6));
	vec2 ahead = vec2(delta.x < 0.0 ? 0.0 : 1.0, delta.y < 0.0 ? 0.0 : 1.0);
	int top_level = int(max(max_mip, 0.0));
	int level = 0;
	// The first 1.5 pixels are the start's own surface.
	float t = 1.5 / pixels;
	float t_front = 0.0; // Where a ray that is now behind the depth buffer went behind it.
	float t_free = 0.0; // The last point looked at that was in front of the depth buffer.
	for (int i = 0; i < NEXTGI_SCREEN_MARCH_STEPS && t < 1.0; i++) {
		vec2 position = position0 + delta * t;
		float cell = float(1 << level);
		vec2 index = floor(clamp(position, vec2(0.0), screen - 0.5) / cell);
		vec2 border = ((index + ahead) * cell - position0) * inv_delta;
		// A hundredth of a pixel past the border, into the next cell.
		float t_exit = min(max(min(border.x, border.y), t) + 0.01 / pixels, 1.0);
		// Depth is linear on screen, so the ray is farthest from the camera at one end of the cell.
		float ray_z = min(mix(start_uv.z, end_uv.z, t), mix(start_uv.z, end_uv.z, t_exit));
		ivec2 texel = min(ivec2(index), textureSize(NEXTGI_SCREEN_HIZ_TEX, level) - 1);
		float cell_z = texelFetch(NEXTGI_SCREEN_HIZ_TEX, texel, level).r;
		if (ray_z >= cell_z) {
			t = t_exit;
			t_front = t;
			t_free = t;
			// One level coarser in a new cell of that level. In the same one the ray was just sent down here.
			vec2 parent = floor(index * 0.5);
			vec2 next = floor((position0 + delta * t) / (2.0 * cell));
			if (level < top_level && (next.x != parent.x || next.y != parent.y)) {
				level++;
			}
			continue;
		}
		if (level > 0) {
			level--;
			continue;
		}
		// One pixel, where the ray is halfway through it.
		float t_middle = 0.5 * (t + t_exit);
		vec2 middle = position0 + delta * t_middle;
		float scene_z = nextgi_screen_march_depth(texel, cell_z, middle, textureSize(NEXTGI_SCREEN_HIZ_TEX, 0) - 1);
		if (scene_z > 0.0) {
			float scene_distance = max(length(nextgi_view_reconstruct(inv_view_proj, middle / screen, scene_z) - camera), 0.001);
			float ray_distance = length(nextgi_screen_march_point(start, end, w0, w1, t_middle) - camera);
			if (ray_distance > scene_distance + max(0.01, 0.002 * scene_distance)) {
				if (ray_distance < scene_distance * (1.0 + NEXTGI_SCREEN_THICKNESS)) {
					// Where the ray went behind the surface, which may be a few pixels back for one that grazes it.
					float t_hit = t_front > 0.0 ? min(t_front + 0.5 / pixels, t_middle) : t_middle;
					march.hit = true;
					march.uv = (position0 + delta * t_hit) / screen;
					march.end = nextgi_screen_march_point(start, end, w0, w1, t_hit);
					return march;
				}
				break;
			}
			if (ray_distance <= scene_distance) {
				t_front = t_exit;
				t_free = t_middle; // The rest of the pixel was not looked at. Toward the horizon that can be meters.
			}
		} else {
			t_front = t_exit;
			t_free = t_exit;
		}
		t = t_exit;
	}
	march.end = nextgi_screen_march_point(start, end, w0, w1, t_free);
	return march;
}

#endif // NEXTGI_SCREEN_MARCH_INC_GLSL
