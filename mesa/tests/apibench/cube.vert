#version 450
layout(location = 0) in vec3 pos;
layout(location = 1) in vec3 nrm;
layout(location = 2) in vec2 uv;
layout(set = 0, binding = 0) uniform U { mat4 mvp; mat4 model; vec4 light; } u;
layout(location = 0) out vec3 v_n;
layout(location = 1) out vec2 v_uv;
void main() {
   v_n = mat3(u.model) * nrm;
   v_uv = uv;
   gl_Position = u.mvp * vec4(pos, 1.0);
}
