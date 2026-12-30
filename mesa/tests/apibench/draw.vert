#version 450
layout(location = 0) in vec2 pos;
layout(push_constant) uniform P { vec4 xform; vec4 col; } p;
void main() {
   gl_Position = vec4(p.xform.xy + pos * p.xform.zw, 0.0, 1.0);
}
