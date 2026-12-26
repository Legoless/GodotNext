// How a surface that a NextGI ray hits reflects a light.
// GodotNext: they are plain functions, so test_nextgi_hit_lighting.cpp runs them on the CPU ([NextGI]).

// The share of light a surface reflects head-on, as F0() in scene_forward_lights_inc.glsl. A material's specular of 0.5,
// the default, gives 4%.
vec3 nextgi_hl_f0(vec3 p_albedo, float p_metallic, float p_specular) {
	return mix(vec3(0.16 * p_specular * p_specular), p_albedo, p_metallic);
}

// The same at an angle. A surface that reflects less than 2% head-on reflects less than everything at grazing angles too.
vec3 nextgi_hl_fresnel(vec3 p_f0, float p_metallic, float p_cos) {
	float f90 = clamp(dot(p_f0, vec3(50.0 * 0.33)), p_metallic, 1.0);
	return p_f0 + (vec3(f90) - p_f0) * pow(clamp(1.0 - p_cos, 0.0, 1.0), 5.0);
}

// Godot PBR direct lighting BRDF (Lambert diffuse + Trowbridge-Reitz GGX specular + Smith-GGX visibility + Schlick Fresnel).
vec3 nextgi_hl_eval_brdf(vec3 p_albedo, float p_metallic, float p_specular, float p_roughness, vec3 p_n, vec3 p_v, vec3 p_l) {
	float n_dot_v = max(dot(p_n, p_v), 1e-4);
	float n_dot_l = max(dot(p_n, p_l), 0.0);
	if (n_dot_l <= 0.0) {
		return vec3(0.0);
	}
	vec3 diffuse = (p_albedo * (1.0 - p_metallic)) * (1.0 / NEXTGI_HL_PI);
	vec3 h = normalize(p_v + p_l);
	float n_dot_h = max(dot(p_n, h), 0.0);
	float v_dot_h = max(dot(p_v, h), 0.0);

	float r = clamp(p_roughness, 0.045, 1.0);
	float a = r * r;
	float a2 = a * a;

	float d_denom = (n_dot_h * n_dot_h) * (a2 - 1.0) + 1.0;
	float d_term = a2 / max(NEXTGI_HL_PI * d_denom * d_denom, 1e-7);

	float gv = n_dot_l * sqrt(n_dot_v * n_dot_v * (1.0 - a2) + a2);
	float gl = n_dot_v * sqrt(n_dot_l * n_dot_l * (1.0 - a2) + a2);
	float vis = 0.5 / max(gv + gl, 1e-5);

	return diffuse + nextgi_hl_fresnel(nextgi_hl_f0(p_albedo, p_metallic, p_specular), p_metallic, v_dot_h) * (d_term * vis);
}
