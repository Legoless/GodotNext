// NextGI ray-query include (D5). Not a standalone shader: the includer declares
// #version 460 and GL_EXT_ray_query, then defines NEXTGI_TLAS as its
// accelerationStructureEXT uniform, then includes this file.
//
// Rules for every includer:
// - Opaque-only traversal: gl_RayFlagsOpaqueEXT, one rayQueryProceedEXT, no candidate loop. GodotNext:
//   nextgi_shadow_policy (#145): the one exception is the shadow-ray include (nextgi_shadow_ray_inc.glsl), whose
//   candidate loop plan §21.3 M4 requires for alpha-tested casters and unallocated caster masks.
// - Workgroup shared memory stays at or under 8 KiB.
// - Do not fetch triangle vertex positions, do not build an acceleration structure
//   from a 64-bit address (OpConvertUToAccelerationStructureKHR), and do not read
//   a shader-binding-table record offset. SPIRV-Cross MSL cannot translate those.
//   The source lint that enforces this is documented in docs/godotnext/fleet.md.

#ifndef NEXTGI_RT_INC_GLSL
#define NEXTGI_RT_INC_GLSL

// GodotNext: ps_swrt_trace (#186). The hit record and the records are tier-neutral includes.
#include "nextgi_hit_inc.glsl"

// GodotNext: nextgi_shadow_policy (#145). GI rays see the TLAS instances with bit 7 (next_gi_shadow_policy.h):
// the instances they saw before, and none of the shadow-only ones (alpha-tested and translucent surfaces, D17).
const uint NEXTGI_RT_MASK_GI = 0x80u;

NextGIHit nextgi_trace_opaque(vec3 origin, float tmin, vec3 dir, float tmax, uint mask, uint ray_flags) {
	rayQueryEXT rq;
	rayQueryInitializeEXT(rq, NEXTGI_TLAS, ray_flags, mask, origin, tmin, dir, tmax);
	// Opaque flags commit the hit inside this single proceed. No candidate loop.
	rayQueryProceedEXT(rq);

	NextGIHit hit;
	uint committed = rayQueryGetIntersectionTypeEXT(rq, true);
	hit.hit = committed != gl_RayQueryCommittedIntersectionNoneEXT;
	hit.t = rayQueryGetIntersectionTEXT(rq, true);
	hit.custom_index = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
	hit.geometry_index = rayQueryGetIntersectionGeometryIndexEXT(rq, true);
	hit.primitive = rayQueryGetIntersectionPrimitiveIndexEXT(rq, true);
	hit.bary = rayQueryGetIntersectionBarycentricsEXT(rq, true);
	hit.front_face = rayQueryGetIntersectionFrontFaceEXT(rq, true);
	return hit;
}

NextGIHit nextgi_trace_opaque(vec3 origin, float tmin, vec3 dir, float tmax, uint mask) {
	return nextgi_trace_opaque(origin, tmin, dir, tmax, mask, gl_RayFlagsOpaqueEXT);
}

#ifdef MODE_FAR_FIELD
#define NEXTGI_NEAR_TRACE_RESTORE NEXTGI_TLAS
#undef NEXTGI_TLAS
#define NEXTGI_TLAS nextgi_tlas
NextGIHit nextgi_trace_near_opaque(vec3 origin, vec3 dir, float tmax) {
	return nextgi_trace_opaque(origin, 0.0, dir, tmax, NEXTGI_RT_MASK_GI);
}

// GodotNext: nextgi_vis_first_hit (#316). Near-TLAS visibility-only query for MODE_FAR_FIELD.
bool nextgi_trace_near_occluded(vec3 origin, float tmin, vec3 direction, float tmax) {
	return nextgi_trace_opaque(origin, tmin, direction, tmax, NEXTGI_RT_MASK_GI, gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT).hit;
}
#undef NEXTGI_TLAS
#define NEXTGI_TLAS NEXTGI_NEAR_TRACE_RESTORE
#undef NEXTGI_NEAR_TRACE_RESTORE
#endif

#include "nextgi_records_inc.glsl"

// Same query as nextgi_trace_opaque. The proceed stays in that one function.
bool nextgi_trace(vec3 origin, vec3 direction, float tmax, out NextGIHit hit) {
	hit = nextgi_trace_opaque(origin, 0.0, direction, tmax, NEXTGI_RT_MASK_GI);
	return hit.hit;
}

// GodotNext: nextgi_wrc_vis_first_hit (#311). Visibility-only query (any opaque hit in [tmin, tmax])
// reusing nextgi_trace_opaque()'s single proceed. Returns true when an opaque surface blocks the segment.
bool nextgi_trace_occluded(vec3 origin, float tmin, vec3 direction, float tmax) {
	return nextgi_trace_opaque(origin, tmin, direction, tmax, NEXTGI_RT_MASK_GI, gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT).hit;
}

// GodotNext: ps_swrt_trace (#186). The WRC lookups carry no ray query, so the
// software tier includes them without this file.
#include "nextgi_wrc_sample_inc.glsl"

#endif // NEXTGI_RT_INC_GLSL
