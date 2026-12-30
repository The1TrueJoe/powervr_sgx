#version 450
layout(set = 0, binding = 0) uniform U { vec4 time; } u;
layout(set = 0, binding = 1) uniform sampler2D tex;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 color;
void main() {
   float t = u.time.x;
   vec2 d = vec2(sin(v_uv.y * 12.0 + t), cos(v_uv.x * 10.0 + t * 1.3)) * 0.02;
   vec4 a = texture(tex, v_uv + d);
   vec4 b = texture(tex, v_uv * 2.0 - d * 3.0);
   float fres = 1.0 - abs(dot(normalize(vec3(v_uv - 0.5, 0.5)), vec3(0.0, 0.0, 1.0)));
   float band = max(sin((v_uv.x + v_uv.y) * 20.0 + t * 2.0), 0.0);
   band = band * band * band * band;
   color = vec4(mix(a.rgb, b.rgb, 0.35) * (0.6 + 0.4 * fres) + band * 0.25, 1.0);
}
