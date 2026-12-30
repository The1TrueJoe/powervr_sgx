#version 450
layout(push_constant) uniform P { vec4 xform; vec4 col; } p;
layout(location = 0) out vec4 color;
void main() {
   color = p.col;
}
