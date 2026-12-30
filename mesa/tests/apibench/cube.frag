#version 450
layout(set = 0, binding = 0) uniform U { mat4 mvp; mat4 model; vec4 light; } u;
layout(set = 0, binding = 1) uniform sampler2D tex;
layout(location = 0) in vec3 v_n;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 color;
void main() {
   float d = max(dot(normalize(v_n), u.light.xyz), 0.0);
   color = vec4(texture(tex, v_uv).rgb * (0.2 + 0.8 * d), 1.0);
}
