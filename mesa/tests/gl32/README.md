# GL 3.2 shader_runner tests

piglit `shader_runner` tests for the GL 3.2 pieces piglit doesn't cover on its
own (docs/GL3.md, "GL 3.2"):

    shader_runner mesa/tests/gl32/triangles-adjacency.shader_test -auto -fbo

- `*-adjacency.shader_test`: the four adjacency primitives without a geometry
  shader, drawn from arrays and from a 16-bit index buffer, with the last and
  the first provoking vertex. The adjacent vertices sit in the upper half and
  must not be drawn.
