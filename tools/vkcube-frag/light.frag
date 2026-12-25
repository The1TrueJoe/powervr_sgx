// SPDX-License-Identifier: MIT
// Copyright © 2026 Andrew Haines
#version 400
#extension GL_ARB_separate_shader_objects : enable
#extension GL_ARB_shading_language_420pack : enable
layout (binding = 1) uniform sampler2D tex;
layout (location = 0) in vec4 texcoord;
layout (location = 1) in vec3 frag_pos;
layout (location = 0) out vec4 uFragColor;
const vec3 lightDir = vec3(0.424, 0.566, 0.707);
const vec4 GRAY = vec4(0.8, 0.8, 0.8, 1.0);
const float SRGB_KNEE = 0.0031308, SRGB_SLOPE = 12.92, SRGB_SCALE = 1.055, SRGB_OFFSET = 0.055, SRGB_GAMMA = 2.4;
float enc(float l) { return l <= SRGB_KNEE ? l * SRGB_SLOPE : SRGB_SCALE * pow(l, 1.0 / SRGB_GAMMA) - SRGB_OFFSET; }
vec4 enc(vec4 l) { return vec4(enc(l.r), enc(l.g), enc(l.b), l.a); }
float lit() { vec3 n = normalize(cross(dFdx(frag_pos), dFdy(frag_pos))); return max(0.0, dot(lightDir, n)); }
// the lighting (derivatives, cross, normalize) and the encode, no texture
void main() { uFragColor = enc(lit() * GRAY); }
