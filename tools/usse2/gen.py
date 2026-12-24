# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
"""The USSE2 corpus: one-feature GLSL ES 1.00 shaders for usse2c, printed to
stdout in the corpus format of tools/isa/corpus ("@frag name" / "@vert name"
then the source).

Inputs come from varyings (fragment) or attributes (vertex), so the work stays
in the main program; uniform-only math moves to the secondary update program.
Families vary one thing from a base shader (a register, a constant, an
operator, a predicate) so a diff of two outputs names the bits it moves.

  gen.py                    the u1 corpus
  gen.py --rewrite-bases    the bases for UniFlex opcode rewrites (corpus.sh)
  gen.py --consts           the constant family alone (corpus.sh compiles it
                            with almost no constant SAs, so constants load
                            from memory)
  gen.py --fb               the framebuffer-fetch pair (1.17 compiler only)"""

FHEAD = ("precision highp float;\n"
         "varying vec4 a; varying vec4 b; varying vec4 c; varying vec4 d;\n"
         "uniform vec4 u; uniform vec4 v; uniform vec4 ua[16]; uniform int n;\n"
         "uniform sampler2D s;\n")
VHEAD = ("attribute vec4 p; attribute vec4 q; attribute vec4 r; attribute vec4 t;\n"
         "uniform vec4 k; uniform vec4 ka[16]; uniform int n;\n"
         "varying vec4 o0; varying vec4 o1;\n")


def frag(name, body, decl="", prec="highp"):
    head = FHEAD.replace("highp", prec, 1)
    return f"@frag {name}\n{head}{decl}void main() {{ {body} }}\n"


def vert(name, body, decl=""):
    return f"@vert {name}\n{VHEAD}{decl}void main() {{ {body} }}\n"


def fl(x):
    s = repr(float(x))
    return s if "e" not in s else f"{x:.10f}"


def moves():
    out = []
    # register numbers: which varying / which output
    for i, v in enumerate("abcd"):
        out.append(frag(f"mv_{v}", f"gl_FragColor = {v};"))
    for i, v in enumerate("pqrt"):
        out.append(vert(f"vmv_{v}", f"gl_Position = {v};"))
    out.append(vert("vmv_o0", "gl_Position = p; o0 = q;"))
    out.append(vert("vmv_o1", "gl_Position = p; o1 = q;"))
    out.append(vert("vmv_o01", "gl_Position = p; o0 = q; o1 = r;"))
    # write masks and swizzles of a single move
    for m in ["x", "y", "z", "w", "xy", "xyz"]:
        out.append(vert(f"vwm_{m}", f"gl_Position = vec4(0.0); gl_Position.{m} = q.{m};"))
    for sw in ["yzwx", "xxxx", "wzyx", "wwww"]:
        out.append(vert(f"vsw_{sw}", f"gl_Position = p.{sw};"))
    return out


def consts():
    out = []
    # immediate loads: a constant the hardware constant table lacks
    for nm, x in [("1", 1.0), ("2", 2.0), ("3_25", 3.25), ("m7_5", -7.5), ("100", 100.0),
                  ("0_1", 0.1), ("1e6", 1e6), ("pi", 3.14159265)]:
        out.append(vert(f"vk_{nm}", f"gl_Position = vec4({fl(x)});"))
        out.append(vert(f"vkx_{nm}", f"gl_Position = vec4(p.xyz, {fl(x)});"))
        out.append(vert(f"vkm_{nm}", f"gl_Position = p * {fl(x)};"))
    for nm, x in [("3_25", 3.25), ("0_1", 0.1), ("5", 5.0)]:
        out.append(frag(f"fk_{nm}", f"gl_FragColor = a + vec4({fl(x)});"))
    out.append(vert("vk_mix", "gl_Position = vec4(1.0, 2.0, 3.0, 4.0);"))
    out.append(vert("vk_odd", "gl_Position = vec4(3.25, -7.5, 100.0, 0.125);"))
    out.append(vert("vk_zero", "gl_Position = vec4(0.0);"))
    return out


def alu():
    out = []
    ops = {"add": "p + q", "sub": "p - q", "mul": "p * q", "mad": "p * q + r",
           "min": "min(p, q)", "max": "max(p, q)", "dp3": "vec4(dot(p.xyz, q.xyz))",
           "dp4": "vec4(dot(p, q))", "neg": "-p", "abs": "abs(p)", "rcp": "1.0 / p",
           "rsq": "inversesqrt(p)", "sqrt": "sqrt(p)", "exp2": "exp2(p)", "log2": "log2(p)",
           "floor": "floor(p)", "fract": "fract(p)", "sign": "sign(p)", "step": "step(p, q)",
           "addx": "vec4(p.x + q.x)", "mulx": "vec4(p.x * q.x)", "madx": "vec4(p.x * q.x + r.x)",
           "addk": "p + k", "mulk": "p * k"}
    for nm, e in ops.items():
        out.append(vert(f"v_{nm}", f"gl_Position = {e};"))
    fops = {"add": "a + b", "mul": "a * b", "mad": "a * b + c", "addx": "vec4(a.x + b.x)",
            "mulu": "a * u"}
    for nm, e in fops.items():
        for pr in ["highp", "mediump", "lowp"]:
            out.append(frag(f"f_{nm}_{pr[0]}", f"gl_FragColor = {e};", prec=pr))
    return out


def fmad():
    """class 0x00 fma: per-source negate/abs and a uniform addend (docs, float classes)."""
    out = []
    out.append(vert("vfmad_neg_r", "gl_Position = p * q - r;"))
    out.append(vert("vfmad_neg_p", "gl_Position = (-p) * q + r;"))
    out.append(vert("vfmad_abs_p", "gl_Position = abs(p) * q + r;"))
    out.append(vert("vfmad_abs_q", "gl_Position = p * abs(q) + r;"))
    out.append(vert("vfmad_abs_r", "gl_Position = p * q + abs(r);"))
    out.append(vert("vfmad_k", "gl_Position = p * q + k;"))
    # the fma's destination: k plain copies of q into k varyings, then the fma's
    # result into one of them (k = 1: into v0, gl_Position then copied from it)
    for k in range(1, 9):
        d = 0 if k == 1 else 3
        sets = " ".join(f"v{i} = " + ("p * p + q;" if i == d else "q;")
                        for i in range(k))
        decl = " ".join(f"varying vec4 v{i};" for i in range(k)) + "\n"
        out.append(vert(f"vfmad_dst{k}",
                        f"{sets} " + ("gl_Position = v0;" if k == 1 else "gl_Position = q;"),
                        decl))
    # the fma's destination temporary, read through the next instruction: the
    # fma's result is the only temporary left, then t0 * k, * p or p * q. The
    # product p * q (no addend) is an attribute load, which makes the fma it
    # multiplies plain temporary-to-temporary code and so moves the temporary.
    out.append(vert("vfmad_tdst_a", "vec4 t0 = p * q + r; gl_Position = t0 * k;"))
    out.append(vert("vfmad_tdst_b", "vec4 t0 = p * q + p; gl_Position = t0 * k;"))
    out.append(vert("vfmad_tdst_c", "vec4 t0 = p * q + q; gl_Position = t0 * k;"))
    out.append(vert("vfmad_tdst_pq", "vec4 t0 = p * q; gl_Position = t0 * p * q;"))
    # a chain of independent fmas summed: the observed one is the last of N,
    # so N - 1 live results precede it
    for n in range(3, 9):
        fmas = " ".join(f"vec4 t{i} = p * q + r;" for i in range(n))
        out.append(vert(f"vfmad_chain{n}",
                        fmas + " gl_Position = " + " + ".join(f"t{i}" for i in range(n)) + ";"))
    return out


def fma_width():
    """class 0x00 fma width (docs, float classes): the addend's and product's sources,
    the operands written swapped, the modifier bits, and a long program."""
    VH = "".join(f"varying vec4 w{i};" for i in range(4)) + "\n"
    out = []
    out.append(vert("vfma_aa", "gl_Position = p * q + r;"))
    out.append(vert("vfma_aa_r1", "gl_Position = p * q + q;"))
    out.append(vert("vfma_aa_p1", "gl_Position = q * r + p;"))
    out.append(vert("vfma_aa_r3", "gl_Position = r * r + r;"))
    out.append(vert("vfma_aa_sp", "gl_Position = p * q + r.x;"))
    out.append(vert("vfma_aa_sw", "gl_Position = q * p + r;"))
    out.append(vert("vfma_aa_p", "gl_Position = q * r + q;"))
    out.append(vert("vfma_sub", "gl_Position = p * q - r;"))
    out.append(vert("vfma_negp", "gl_Position = (-p) * q + r;"))
    out.append(vert("vfma_absp", "gl_Position = abs(p) * q + r;"))
    out.append(vert("vfma_absq", "gl_Position = p * abs(q) + r;"))
    out.append(vert("vfma_kk", "gl_Position = k * k + r;"))
    # a product of uniforms, then mixed products: the source numbers, a k0 * a0 style
    out.append(vert("vfma_uu", "gl_Position = k * k + k;"))
    out.append(vert("vfma_ku", "gl_Position = k * p + k;"))
    out.append(vert("vfma_kk2", "gl_Position = k * p * p;"))
    # long: many live values first, then the fma
    out.append(vert("vfma_long",
                    "mediump float m; w0 = p; w1 = q; w2 = r; w3 = p;"
                    " gl_Position = r * q;", VH))
    out.append(vert("vfma_long2",
                    "mediump float m; w0 = p; w1 = q; w2 = r; w3 = p;"
                    " gl_Position = q * q;", VH))
    return out


def integer():
    out = []
    # GLSL ES 1.00 int: does the compiler use integer instructions at all?
    ex = {"i2f": "float(int(p.x))", "iadd": "float(int(p.x) + int(q.x))",
          "imul": "float(int(p.x) * int(q.x))", "idiv": "float(int(p.x) / int(q.x))",
          "iadd3": "float(int(p.x) + 3)", "imul4": "float(int(p.x) * 4)",
          "idiv4": "float(int(p.x) / 4)", "ineg": "float(-int(p.x))",
          "iadd_n": "float(int(p.x) + n)", "ilt": "float(int(p.x) < int(q.x))",
          "ieq": "float(int(p.x) == int(q.x))", "bnot": "float(!(p.x < q.x))",
          "band": "float(p.x < q.x && p.y < q.y)", "bor": "float(p.x < q.x || p.y < q.y)",
          "bxor": "float(p.x < q.x ^^ p.y < q.y)"}
    for nm, e in ex.items():
        out.append(vert(f"vi_{nm}", f"gl_Position = vec4({e});"))
    return out


def flow():
    out = []
    # compare and select, compare and branch, loops, discard
    cmps = {"gt": ">", "ge": ">=", "lt": "<", "le": "<=", "eq": "==", "ne": "!="}
    for nm, op in cmps.items():
        out.append(vert(f"vsel_{nm}", f"gl_Position = p.x {op} q.x ? r : t;"))
    out.append(vert("vif", "vec4 x = p; if (p.x > q.x) x = r * t + q; gl_Position = x;"))
    out.append(vert("vif_else", "vec4 x; if (p.x > q.x) x = r * t + q; else x = q * r + t; "
                    "gl_Position = x;"))
    out.append(vert("vif_big", "vec4 x = p; if (p.x > q.x) { x = r * t + q; x = x * x + r; "
                    "x = x * t + p; x = x * q + r; x = sqrt(x); } gl_Position = x;"))
    out.append(vert("vloop_n", "vec4 x = vec4(0.0); for (int i = 0; i < 64; i++) { "
                    "if (i >= n) break; x += p * q; } gl_Position = x;"))
    out.append(vert("vloop_f", "vec4 x = p; for (int i = 0; i < 32; i++) { "
                    "if (x.x > q.x) break; x = x * r + t; } gl_Position = x;"))
    out.append(vert("vloop_k", "vec4 x = p; for (int i = 0; i < 4; i++) x = x * q + r; "
                    "gl_Position = x;"))
    out.append(frag("fdisc", "if (a.x > b.x) discard; gl_FragColor = c;"))
    out.append(frag("fdisc_lt", "if (a.x < b.x) discard; gl_FragColor = c;"))
    out.append(frag("fif", "vec4 x = a; if (a.x > b.x) x = c * d + b; gl_FragColor = x;"))
    out.append(frag("floop_n", "vec4 x = vec4(0.0); for (int i = 0; i < 64; i++) { "
                    "if (i >= n) break; x += a * b; } gl_FragColor = x;"))
    return out


def memory():
    out = []
    # dynamically indexed uniforms (loads) and temporaries (loads and stores)
    out.append(vert("vld_ka", "gl_Position = p * ka[int(q.x)];"))
    out.append(vert("vld_ka1", "gl_Position = p * ka[int(q.x) + 1];"))
    out.append(vert("vld_kan", "gl_Position = p * ka[n];"))
    out.append(frag("fld_ua", "gl_FragColor = a * ua[int(b.x)];"))
    tmp = "vec4 m[4]; m[0] = p; m[1] = q; m[2] = r; m[3] = t; "
    out.append(vert("vst_tmp", tmp + "m[int(q.x)] = r * t; gl_Position = m[0] + m[1] + m[2] + m[3];"))
    out.append(vert("vld_tmp", tmp + "gl_Position = m[int(q.x)];"))
    out.append(vert("vld_tmp1", tmp + "gl_Position = m[int(q.y)];"))
    out.append(vert("vldst_tmp", tmp + "m[int(q.x)] = r; gl_Position = m[int(q.y)];"))
    out.append(vert("vst_f", "float m[8]; for (int i = 0; i < 8; i++) m[i] = p.x; "
                    "m[int(q.x)] = r.x; gl_Position = vec4(m[int(q.y)]);"))
    # the scratch size the secondary program loads with limm grows with the
    # array, up to every immediate bit
    for n in [2, 4, 16, 1024, 2048, 4096, 32768, 65536, 1048576]:
        out.append(vert(f"varr_{n}", f"vec4 m[{n}]; m[int(q.z)] = p; m[int(q.x)] = q; "
                        "gl_Position = m[int(q.y)];"))
    for n in [3, 5, 1001]:
        out.append(vert(f"varrf_{n}", f"float m[{n}]; m[int(q.z)] = p.x; m[int(q.x)] = q.x; "
                        "gl_Position = vec4(m[int(q.y)]);"))
    out.append(frag("fst_tmp", "vec4 m[4]; m[0] = a; m[1] = b; m[2] = c; m[3] = d; "
                    "m[int(a.x)] = c * d; gl_FragColor = m[int(b.x)];"))
    return out


def texture():
    out = []
    out.append(frag("ftex", "gl_FragColor = texture2D(s, a.xy);"))
    out.append(frag("ftex_dep", "gl_FragColor = texture2D(s, a.xy * b.xy);"))
    out.append(vert("vtex", "gl_Position = p; o0 = vec4(1.0);",
                    decl="uniform sampler2D vs;\n").replace("vec4(1.0)", "texture2DLod(vs, q.xy, 0.0)"))
    # dependent reads: the operands the driver patches (usse2-isa.md, 0x1c
    # dependent reads). ftex_yx's multiply lands the coordinate in pair 1;
    # ftex_bias names its bias in the lod source; ftex_use reads the texel
    # into a general register (mask 0xc); ftex_two covers two reads.
    out.append(frag("ftex_yx", "gl_FragColor = texture2D(s, a.yx * 2.0) + b;"))
    out.append(frag("ftex_bias", "gl_FragColor = texture2D(s, a.xy * 2.0, 1.0);"))
    out.append(frag("ftex_use", "gl_FragColor = min(texture2D(s, a.xy * 2.0), b) + a;"))
    out.append(frag("ftex_two", "gl_FragColor = texture2D(s, a.yx * 2.0) + a * 2.0"
                                " + texture2D(t, b.zw * 2.0);", decl="uniform sampler2D t;\n"))
    out += smp_seq()
    return out


SMPHEAD = ("#extension GL_EXT_shader_texture_lod : enable\n"
           "precision highp float;\n"
           "varying vec4 a; varying vec4 b;\n"
           "#ifdef WITH_U\nuniform vec4 u;\n#endif\n"
           "#ifdef WITH_T\nuniform sampler2D t;\n#endif\n"
           "#ifdef WITH_C\nuniform samplerCube c;\n#endif\n"
           "uniform sampler2D s;\n")


def sfrag(name, defs, decl, body):
    """A fragment shader of the smp_seq family: only the decls the body uses."""
    return (f"@frag {name}\n#define {defs}\n{SMPHEAD}{decl}"
            f"void main() {{ {body} }}\n")


def smp_seq():
    """The dependent read's word and the words around it (usse2-isa.md, 0x1c
    sequential reads): the plain read to the output, the same read added to a
    varying (the texel then waits past the wdf in a general register), two
    reads under one wdf, a read whose coordinate is the previous read's text,
    the cube read, a bias, an explicit lod and gradients, and the projective
    read (the divide is the shader's, then a plain 2D word). Each shader
    declares only what it uses, so all of them compile."""
    out = [sfrag("smpc_out", "NONE", "", "gl_FragColor = texture2D(s, a.xy * 2.0);")]
    out.append(sfrag("smpc_use", "NONE", "", "gl_FragColor = texture2D(s, a.xy * 2.0) + a;"))
    out.append(sfrag("smpc_two", "WITH_T", "",
                     "gl_FragColor = texture2D(s, a.xy * 2.0) + a * 3.0"
                     " + texture2D(t, b.zw * 2.0);"))
    out.append(sfrag("smpc_wait", "NONE", "",
                     "vec4 x = texture2D(s, a.xy * 2.0); vec4 y = a * 3.0;"
                     " gl_FragColor = x + y;"))
    out.append(sfrag("smpc_chain", "WITH_T", "",
                     "vec4 x = texture2D(s, a.xy * 2.0); gl_FragColor = texture2D(t, x.xy);"))
    # the same two frames with a literal coordinate: each then starts on its
    # coordinate's multiply, so the reads sit one index earlier
    out.append(sfrag("smpc_two2", "WITH_T", "",
                     "gl_FragColor = texture2D(s, a.xy * 2.0) + a * 2.0"
                     " + texture2D(t, b.zw * 2.0);"))
    out.append(sfrag("smpc_wait2", "NONE", "",
                     "vec4 x = texture2D(s, a.xy * 2.0); vec4 y = a * 2.0;"
                     " gl_FragColor = x + y;"))
    # smpc_use's frame with the texel only copied: pairs the mask's run
    out.append(sfrag("smpc_copy", "NONE", "",
                     "vec4 x = texture2D(s, a.xy * 2.0); vec4 y = a * 2.0;"
                     " gl_FragColor = x + y * 0.0;"))
    out.append(sfrag("smpc_cube", "WITH_C", "",
                     "gl_FragColor = textureCube(c, a.xyz * 2.0) + a;"))
    # the cube coordinate built in ordinary registers and normalised, and a
    # cube bias (the coordinate is i0, the bias is src2)
    out.append(sfrag("smpc_cube_sel", "WITH_C", "",
                     "gl_FragColor = textureCube(c, vec3(a.x, -a.y, 1.0)) + a;"))
    out.append(sfrag("smpc_cube_norm", "WITH_C", "",
                     "gl_FragColor = textureCube(c, normalize(a.xyz * 2.0 - 1.0)) + a;"))
    out.append(sfrag("smpc_cube_bias", "WITH_C", "uniform vec4 u;\n",
                     "gl_FragColor = textureCube(c, a.xyz * 2.0, u.x) + a;"))
    out.append(sfrag("smpc_bias", "WITH_U", "",
                     "gl_FragColor = texture2D(s, a.xy * 2.0, u.x) + a;"))
    out.append(sfrag("smpc_bias_var", "NONE", "",
                     "gl_FragColor = texture2D(s, a.xy * 2.0, b.x) + a;"))
    out.append(sfrag("smpc_lodx", "WITH_U", "",
                     "gl_FragColor = texture2DLodEXT(s, a.xy * 2.0, u.x) + a;"))
    out.append(sfrag("smpc_grad", "NONE", "",
                     "gl_FragColor = texture2DGradEXT(s, a.xy * 2.0, a.yx, a.yx);"))
    out.append(sfrag("smpc_grad_use", "NONE", "",
                     "gl_FragColor = texture2DGradEXT(s, a.xy * 2.0, b.xy, b.zw) + a;"))
    out.append(sfrag("smpc_proj", "NONE", "", "gl_FragColor = texture2DProj(s, a * 2.0);"))
    out.append(sfrag("smpc_proj_use", "NONE", "",
                     "gl_FragColor = texture2DProj(s, a * 2.0) + a;"))
    return out


def rewrite_bases():
    """Bases for UniFlex opcode rewrites (usse2c -u 0:OP): each has one
    UniFlex ADD (opcode 0), with operands of different kinds and widths."""
    out = []
    out.append(vert("rb_vec4", "gl_Position = p + q;"))
    out.append(vert("rb_x", "gl_Position = vec4(p.x + q.x);"))
    out.append(vert("rb_xy", "gl_Position = vec4(p.xy + q.xy, 0.0, 1.0);"))
    out.append(vert("rb_xyz", "gl_Position = vec4(p.xyz + q.xyz, 1.0);"))
    out.append(vert("rb_k", "gl_Position = p + k;"))
    out.append(vert("rb_kx", "gl_Position = vec4(p.x + k.x);"))
    out.append(vert("rb_o0", "gl_Position = p; o0 = q + r;"))
    out.append(vert("rb_rq", "gl_Position = vec4(r.x + q.y);"))
    out.append(frag("rb_frag", "gl_FragColor = a + b;"))
    out.append(frag("rb_fragx", "gl_FragColor = vec4(a.x + b.x);"))
    return out


def vmovs():
    """class 0x07 moves: one swizzle or register at a time (docs, vector classes)."""
    out = []
    # one swizzle per shader, on a word no other efo follows (y and w share the
    # repeated copy's number, so each gets a shader of its own)
    for sw in ["xyzw", "wzyx", "yyyy", "xxxx"]:
        out.append(vert(f"vswn_{sw}", f"gl_Position = -p.{sw}; o0 = abs(q);"))
    out.append(vert("vswn_zxyw", "gl_Position = -p.zxyw; o0 = abs(q);"))
    # source bank: uniform into a temporary, attribute, the second varying
    for nm, u in [("k", "k"), ("kxyzw", "k.xyzw"), ("kw", "k.wzyx")]:
        out.append(vert(f"vsb_{nm}", f"gl_Position = p; o0 = {u};"))
    out.append(frag("fswn_wzyx", "gl_FragColor = a.wzyx;"))
    out.append(frag("fswn_x", "gl_FragColor = a.xxxx;"))
    # the destination: which lanes of gl_Position are written, and a varying
    # written after it. The compiler numbers an output by the order its writes
    # appear, so these reach the move's destination slot in sequence.
    out.append(vert("vspl_o1", "o0 = vec4(0.0); o0.w = q.y; gl_Position = p;"))
    out.append(vert("vspl_o2", "o0 = vec4(0.0); o0.w = q.w; gl_Position = p;"))
    out.append(vert("vspl_o3", "o0 = vec4(0.0); o0.w = q.y; gl_Position = p;"
                              "o1.w = q.y;"))
    out.append(vert("vspl_pa1", "o0 = q; gl_Position.xyz = p.xyz;"
                                "gl_Position.w = q.w;"))
    out.append(vert("vspl_ow", "gl_Position = vec4(q.z);"
                               "gl_Position.w = p.x;"))
    out.append(vert("vspl_z", "gl_Position = vec4(1.0, q.x, q.y, 1.0);"
                              "gl_Position = vec4(1.0, q.xy.yx, 1.0);"))
    out.append(vert("vspl_zy", "gl_Position = vec4(1.0, q.x, q.y, 1.0);"
                               "gl_Position = vec4(1.0, q.w, q.y, 1.0);"))
    # the source component select: one attribute component broadcast to all four
    # lanes, so only the select changes between these
    for sw in ["xxxx", "yyyy", "zzzz", "wwww"]:
        out.append(vert(f"vsx_{sw}", f"gl_Position = p.{sw};"))
    # the source register slot: the attribute that feeds a varying write is the
    # first, second, third or fourth one used, so the slot counts with it
    out.append(vert("vsl_0", "gl_Position = p; o0 = p.yyyy;"))
    out.append(vert("vsl_1", "gl_Position = p; o0 = t.yyyy;"))
    out.append(vert("vsl_2", "gl_Position = p; o0 = q.yyyy; o1 = t.yyyy;"))
    out.append(vert("vsl_3", "gl_Position = p; o0 = q.yyyy; o1 = r.yyyy;"
                             "o2 = t.yyyy;",
                    decl="varying vec4 o2;\n"))
    out.append(vert("vsl_4", "gl_Position = p; o0 = q.yyyy; o1 = r.yyyy;"
                             "o2 = p.yyyy; o3 = t.yyyy;",
                    decl="varying vec4 o2; varying vec4 o3;\n"))
    # the source bank: a uniform where an attribute is
    out.append(vert("vsu_k", "gl_Position = k;"))
    out.append(vert("vsu_ka", "gl_Position = ka[5];"))
    # the destination: which lanes of gl_Position the move writes
    out.append(vert("vdst_all", "gl_Position = p;"))
    out.append(vert("vdst_xy", "gl_Position.xy = p.xy;"))
    out.append(vert("vdst_zw", "gl_Position.zw = p.zw;"))
    out.append(vert("vdst_xz", "gl_Position.x = p.x; gl_Position.z = p.z;"))
    out.append(vert("vdst_yw", "gl_Position.y = p.y; gl_Position.w = p.w;"))
    # a swizzle whose components are all different is not a 0x07 word
    out.append(vert("vrn_wzyx", "gl_Position = p.wzyx;"))
    out.append(vert("vrn_zxyw", "gl_Position = p.zxyw;"))
    return out


XHEAD = ("varying vec4 a; varying vec4 b; varying vec4 c; varying vec4 d;\n"
         "uniform vec4 u; uniform sampler2D s;\n")


def xfrag(name, head, body, decl="", prec="highp"):
    """A fragment shader whose #extension line comes first, before precision."""
    return (f"@frag {name}\n{head}precision {prec} float;\n{XHEAD}{decl}"
            f"void main() {{ {body} }}\n")


def ext():
    """The GLSL ES extensions the stock compiler accepts (docs, Shader
    extensions). Each is a base plus the feature, so the class histogram of the
    pair names what the extension reaches. Only shaders that compile are here:
    the rejected names are recorded in the doc, not in the corpus."""
    D = "#extension GL_OES_standard_derivatives : require\n"
    L = "#extension GL_EXT_shader_texture_lod : require\n"
    E = "#extension GL_OES_EGL_image_external : require\n"
    out = []
    # derivatives: one component, a whole vector, four at once, and lowp
    out.append(xfrag("xd_dx", D, "gl_FragColor.x = dFdx(a.x);"))
    out.append(xfrag("xd_dy", D, "gl_FragColor.x = dFdy(a.x);"))
    out.append(xfrag("xd_fw", D, "gl_FragColor.x = fwidth(a.x);"))
    out.append(xfrag("xd_vec", D, "gl_FragColor = dFdx(a) + dFdy(a);"))
    out.append(xfrag("xd_pack", D, "gl_FragColor = vec4(dFdx(a.x), dFdy(a.x),"
                                   " dFdx(a.y), dFdy(a.y));"))
    out.append(xfrag("xd_lowp", D, "gl_FragColor = vec4(dFdx(a.x), 0.0, 0.0, 1.0);",
                     prec="lowp"))
    # texture lod: the EXT-suffixed names, with and without other work
    out.append(xfrag("xl_lod", L, "gl_FragColor = texture2DLodEXT(s, a.xy, 1.0);"))
    out.append(xfrag("xl_lod_mix", L,
                     "gl_FragColor = texture2DLodEXT(s, a.xy, 1.0) + a;"))
    out.append(xfrag("xl_proj", L,
                     "gl_FragColor = texture2DProjLodEXT(s, a.xyzw, 1.0);"))
    out.append(xfrag("xl_grad", L,
                     "gl_FragColor = texture2DGradEXT(s, a.xy, a.zw, a.zw);"))
    # an external-image sampler reads exactly as a sampler2D does
    out.append(xfrag("xe_img", E, "gl_FragColor = texture2D(se, a.xy) + a;",
                     decl="uniform samplerExternalOES se;\n"))
    # gl_FragData exists without GL_EXT_draw_buffers, as an array of one
    out.append(xfrag("xf_data0", "", "gl_FragData[0] = a;"))
    out.append(xfrag("xf_v100", "#version 100\n", "gl_FragColor = a;"))
    return out


def fb():
    """Framebuffer fetch (lab, 1.17 compiler): the base and the fetch it is
    compared with, then the fetch with one source. Index 0 is the only one:
    index 1 is out of bounds with the same "array size is 1" as gl_FragData."""
    F = "#extension GL_EXT_shader_framebuffer_fetch : require\n"
    out = []
    out.append(frag("fb_base", "gl_FragColor = a;"))
    out.append(xfrag("fb_fetch", F, "gl_FragColor = gl_LastFragData[0];"))
    out.append(xfrag("fb_fetch_add", F, "gl_FragColor = gl_LastFragData[0] + a;"))
    out.append(xfrag("fb_fetch_mul", F, "gl_FragColor = gl_LastFragData[0] * a;"))
    return out


def lfrag(name, decl, body, prec="highp"):
    """A fragment shader declaring only the varyings given (the list A sweep)."""
    return (f"@frag {name}\nprecision {prec} float;\n{decl}"
            f"void main() {{ {body} }}\n")


def lvert(name, decl, body):
    return f"@vert {name}\n{decl}void main() {{ {body} }}\n"


def indexed():
    """Indexed addressing as the compiler uses it: a running index loaded with
    ima16 into idx1, read as idx1[<reg>+<offset>] by the scalar and vector
    float forms, and temporary arrays spilled to the scratch (ld.l.d/st.l.d).
    The lab/idx probes ask what the indexed operand's fields say on hardware."""
    out = []
    # indexed uniform array reads: one source, the same idiom
    out.append(frag("idx_ua", "gl_FragColor = a * ua[int(b.x)];"))
    init4 = "m[0] = a; m[1] = b; m[2] = a * 2.0; m[3] = b * 3.0; "
    initx = "m[0] = a.x; m[1] = b.x; m[2] = a.y; m[3] = b.y; "
    # vec4 and float temporary arrays read at a running index
    out.append(frag("idx_tmp_v4", "vec4 m[4]; " + init4 +
                    "gl_FragColor = m[int(a.x)];"))
    out.append(frag("idx_tmp_f4", "float m[4]; " + initx +
                    "gl_FragColor = vec4(m[int(a.x)]);"))
    # a dynamic write at a running index, then a read at another
    out.append(frag("idx_twr", "vec4 m[4]; m[0] = a; m[1] = b; m[2] = a; m[3] = b; "
                    "m[int(a.x)] = a + b; gl_FragColor = m[0] + m[int(b.y)];"))
    out.append(vert("idx_v_ua", "gl_Position = p * ka[int(q.x)];"))
    return out


def varyings():
    """The iteration list (docs, "Varyings: the iteration list"). One
    property per shader: the number, the size, the precision, the order, the
    use of a varying, and a texture sample after it. The vertex half records
    which o registers the varyings follow gl_Position in."""
    L = "#extension GL_EXT_shader_texture_lod : enable\n"
    V4 = "varying vec4 v0;\n"
    out = []
    for n in range(1, 5):
        d = "".join(f"varying vec4 v{i};\n" for i in range(n))
        e = " + ".join(f"v{i}" for i in range(n))
        out.append(lfrag(f"vy_{n}v4", d, f"gl_FragColor = {e};"))
    out.append(lfrag("vy_1f", "varying float v0;\n", "gl_FragColor = vec4(v0);"))
    out.append(lfrag("vy_1v2", "varying vec2 v0;\n", "gl_FragColor = vec4(v0, 0.0, 1.0);"))
    out.append(lfrag("vy_1v3", "varying vec3 v0;\n", "gl_FragColor = vec4(v0, 1.0);"))
    out.append(lfrag("vy_21", "varying vec2 v0; varying vec4 v1;\n",
                     "gl_FragColor = vec4(v0, v1.zw);"))
    out.append(lfrag("vy_41", "varying vec4 v0; varying float v1;\n",
                     "gl_FragColor = v0 + vec4(v1);"))
    # a varying uses the components it is read with in an expression
    out.append(lfrag("vy_vone", V4, "gl_FragColor = vec4(v0.xy, 0.0, 1.0);"))
    out.append(lfrag("vy_vtwo", V4, "gl_FragColor.yz = v0.yz;"))
    # precision: the entry's format, and the highp move class
    out.append(lfrag("vy_m", V4, "gl_FragColor = v0;", prec="mediump"))
    out.append(lfrag("vy_m32", "varying vec2 v0; varying vec4 v1;\n",
                     "gl_FragColor = vec4(v0, v1.zw);", prec="mediump"))
    out.append(lfrag("vy_hm", "varying mediump vec4 v0;\n", "gl_FragColor = v0;"))
    out.append(lfrag("vy_l", V4, "gl_FragColor = v0;", prec="lowp"))
    # a plain sample after iterations, and nothing but the sample
    out.append(lfrag("vy_s", V4 + "uniform sampler2D s;\n",
                     "gl_FragColor = texture2D(s, v0.xy);"))
    out.append(lfrag("vy_vs", "varying vec4 v0; varying vec2 v1; uniform sampler2D s;\n",
                     "gl_FragColor = texture2D(s, v0.xy) + vec4(v1, 0.0, 1.0);"))
    out.append(lfrag("vy_sv", "varying vec2 v0; varying vec4 v1; uniform sampler2D s;\n",
                     "gl_FragColor = texture2D(s, v0) + vec4(v1.g);"))
    out.append(lfrag("vy_dep", V4 + "uniform sampler2D s;\n",
                     "gl_FragColor = texture2D(s, v0.xy * 2.0);"))
    out.append(xfrag("vy_lod", L, "gl_FragColor = texture2DLodEXT(s, a.xy, 0.0) + a.zwzw;"))
    # the vertex half: which o pairs each varying follows position in
    P = "attribute vec4 p;\n"
    out.append(lvert("vy_v1", P + V4, "gl_Position = p; v0 = p.yxzw;"))
    out.append(lvert("vy_v2", P + V4 + "varying vec4 v1;\n",
                     "gl_Position = p; v0 = p.yxzw; v1 = p.zwxy;"))
    out.append(lvert("vy_v21", P + V4 + "varying vec2 v1;\n",
                     "gl_Position = p; v0 = p; v1 = p.zw;"))
    return out


def kmscube():
    """a 4x4 matrix times a position, as kmscube's smooth cube multiplies them
    (gl_Position = mw * p), and with the operands written the other way round:
    the position on the left is a class 0x07 move, not a multiply, to the stock
    compiler (the position moved into r, the matrix times r pair by pair)."""
    M = "uniform mat4 mw; uniform vec4 u2;\n"
    out = []
    out.append(vert("kmc_mvp", "gl_Position = mw * p; o0 = p;", M))
    out.append(vert("kmc_mvp_u", "gl_Position = mw * p + u2; o0 = p;", M))
    out.append(vert("kmc_sw", "gl_Position = p * mw + u2; o0 = p;", M))
    out.append(vert("kmc_sw_zwxy", "gl_Position = p.zwxy * mw + u2; o0 = p;", M))
    out.append(vert("kmc_sw_wzyx", "gl_Position = p.wzyx * mw + u2; o0 = p;", M))
    out.append(vert("kmc_sw_yzwx", "gl_Position = p.yzwx * mw + u2; o0 = p;", M))
    return out


def selects():
    """?: as the stock compiler builds it: a testmask, a copy of the true value
    and two class 0x07 selects (lab/sel07). One thing changes per shader: the
    operator, the condition's lane and operand, the arms' order and kind, the
    values' swizzles, a component-wise select, two selects, a fold, a nested
    select. They are vertex sources: the fragment header's a, b, c are varyings
    there, so a fragment copy would read different words."""
    out = []

    def v(nm, cond, x, y):
        out.append(vert(nm, "gl_Position = %s ? %s : %s;" % (cond, x, y)))

    for nm, cond, x, y in (
            ("s07cond_lt", "p.x < q.x", "r", "t"),
            ("s07cond_le", "p.x <= q.x", "r", "t"),
            ("s07cond_gt", "p.x > q.x", "r", "t"),
            ("s07cond_ge", "p.x >= q.x", "r", "t"),
            ("s07cond_eq", "p.x == q.x", "r", "t"),
            ("s07cond_ne", "p.x != q.x", "r", "t"),
            ("s07cond_y", "p.y < q.y", "r", "t"),
            ("s07cond_swap", "p.x > q.x", "r", "t"),
            ("s07cond_not", "!(p.x < q.x)", "r", "t"),
            ("s07cond_ukx", "p.x < k.x", "r", "t"),
            ("s07cond_ukz", "p.x < k.z", "r", "t"),
            ("s07cond_c0", "p.x < 0.0", "r", "t"),
            ("s07cond_and", "p.x < q.x && p.y < q.y", "r", "t"),
            ("s07cond_or", "p.x < q.x || p.y < q.y", "r", "t"),
            ("s07cond_r", "p.x < r.x", "r", "t"),
            ("s07alse_swap", "p.x < q.x", "t", "r"),
            ("s07alse_swapv", "p.x >= q.x", "r", "t"),
            ("s07alse_true", "true", "r", "t"),
            ("s07alse_false", "false", "r", "t"),
            ("s07alse_unifT", "p.x < q.x", "k", "t"),
            ("s07alse_unifF", "p.x < q.x", "r", "k"),
            ("s07alse_unifB", "p.x < q.x", "k", "ka[0]"),
            ("s07alse_const12", "p.x < q.x", "vec4(1.0, 2.0, 3.0, 4.0)",
             "vec4(5.0, 6.0, 7.0, 8.0)"),
            ("s07alse_swz", "p.x < q.x", "r.zzzz", "t"),
            ("s07alse_rev", "p.x < q.x", "r.wzyx", "t.xyzw"),
            ("s07alse_scalar", "p.x < q.x", "vec4(r.z)", "vec4(t.w)"),
            ("s07alse_two", "p.x < q.x", "r", "t"),
            ("s07alse_trs", "p.x < 0.0", "vec4(r.x)", "vec4(1.0, 2.0, 3.0, 4.0)"),
            ("s07alse_sw2", "p.x < q.x", "r.yxwz", "t.wzyx")):
        v(nm, cond, x, y)
    out.append(vert("s07alse_nest",
                    "gl_Position = p.x < q.x ? (p.y < q.y ? r : t) : r;"))
    out.append(vert("s07alse_if", "vec4 w; if (p.x < q.x) w = r; else w = t;"
                    " gl_Position = w;"))
    out.append(vert("s07alse_comp",
                    "gl_Position = vec4(p.x < q.x ? r.x : t.x, p.y < q.y ? r.y : t.y,"
                    " p.z < q.z ? r.z : t.z, p.w < q.w ? r.w : t.w);"))
    out.append(vert("s07alse_two_o1",
                    "gl_Position = p.x < q.x ? r : t; o1 = p.x < q.x ? p : q;"))
    return out


def main():
    import sys
    fams = (moves, consts, alu, fmad, fma_width, integer, flow, memory, texture, vmovs, ext,
            indexed, varyings, kmscube, selects)
    if sys.argv[1:] == ["--rewrite-bases"]:
        fams = (rewrite_bases,)
    elif sys.argv[1:] == ["--consts"]:
        fams = (consts,)
    elif sys.argv[1:] == ["--fb"]:
        fams = (fb,)
    out = []
    for fam in fams:
        out += fam()
    print("".join(out), end="")


if __name__ == "__main__":
    main()