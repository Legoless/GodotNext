// GodotNext: nextgi_view_math. Not a standalone shader.
//
// The Hi-Z screen trace both tiers run before their world trace (#25, #186).
// The includer includes nextgi_view_inc.glsl first, declares the Hi-Z depth
// pyramid and the last frame's color, and defines NEXTGI_SCREEN_HIZ_TEX and
// NEXTGI_SCREEN_LAST_FRAME_TEX as their sampler2D names.

#ifndef NEXTGI_SCREEN_TRACE_INC_GLSL
#define NEXTGI_SCREEN_TRACE_INC_GLSL

#include "nextgi_screen_march_inc.glsl"

// Marches the depth buffer from the origin (nextgi_screen_march()). A hit samples
// the last frame and leaves march_end on the hit. A miss leaves it on the last
// point the ray was seen to reach in front of the depth buffer: where it left the
// screen, passed behind a surface beyond the hit thickness or ran out of steps, as
// UE's screen traces stop and hand over (#186 step 4), or the end of the ray. It is
// the origin when the march got nowhere.
bool nextgi_screen_trace_hiz(mat4 view_proj, mat4 inv_view_proj, vec3 camera, vec2 screen_size, float max_mip, vec3 origin, vec3 direction, float tmax, out vec3 color, out vec3 march_end) {
	NextGIScreenMarch march = nextgi_screen_march(view_proj, inv_view_proj, camera, screen_size, max_mip, origin, origin + direction * tmax);
	color = march.hit ? textureLod(NEXTGI_SCREEN_LAST_FRAME_TEX, march.uv, 0.0).rgb : vec3(0.0);
	march_end = march.end;
	return march.hit;
}

// GodotNext: ps_swrt_trace (#186 step 4).
// r.Lumen.HardwareRayTracing.PullbackBias resumes a screen-traced ray pulled back
// from where the march stopped. Its published default is 8, and UE world units are
// centimeters, so the bias here is 8 cm, taken back from march_end: the last point
// the march saw in front of the depth buffer, so the surface the ray passed behind
// lies after it. On the software tier the caller passes one voxel of the SDF level
// at march_end as the clearance, and the bias grows to it.
const float NEXTGI_SCREEN_PULLBACK_MIN_M = 0.08;

float nextgi_screen_pullback(float clearance) {
	return max(NEXTGI_SCREEN_PULLBACK_MIN_M, clearance);
}

// Whether a screen miss stopped on its way, so the world trace may resume there. A
// ray seen to be free all the way to its end is traced from its origin instead:
// nothing needs to be handed over, and the ray tracing scene also holds what the
// camera does not draw (shadow-only meshes, other layers).
bool nextgi_screen_march_stopped(float marched, float screen_tmax) {
	return marched > 0.0 && marched < 0.999 * screen_tmax;
}

// A screen miss resumes the world trace at marched (the distance from the origin
// to march_end), pulled back toward the origin. The distance from the origin to
// the resumed origin is returned. It is 0, and the trace starts at the origin,
// when the march got nowhere (marched is 0) and when the pulled-back point lies
// within the clearance of the origin: the software tier cannot tell the two apart
// there, and a trace from the origin keeps its escape rule.
float nextgi_screen_resume(vec3 origin, vec3 direction, float marched, float world_tmax, float clearance, out vec3 trace_origin, out float trace_tmax) {
	trace_origin = origin;
	trace_tmax = world_tmax;
	float resume = marched - nextgi_screen_pullback(clearance);
	if (!(resume > max(clearance, 0.001))) {
		return 0.0;
	}
	trace_origin = origin + direction * resume;
	trace_tmax = max(world_tmax - resume, 0.0);
	return resume;
}

#endif // NEXTGI_SCREEN_TRACE_INC_GLSL
