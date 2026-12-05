#!/usr/bin/env python3
"""The GLSL ES 3.20 output of the Xenos shader translator (for the GLES 3.2 renderer on the H700's Mali-G31), as edits
to upstream: port/tools/xenos_spirv glsl.odin / glsl_io.odin / glsl_helpers.odin (the GLSL ES backend, modelled on the
HLSL one), shaderpack --glsl (pack version 5, port/tools/shaderpack/glsl.odin) and its format in
port/shaders/shader_pack.h. Shared code changes are additive only: the SPIR-V and HLSL outputs stay byte-identical.

Every changed file is rebuilt from the checkout's HEAD plus these edits and every new file is written whole, so the
script is idempotent and reproduces the change on a fresh clone:  python3 patch_gles_shaders.py ~/h700/halo3
It touches no file tools/patch_arm64.py owns.
"""
import os
import subprocess
import sys

REPO = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else '~/h700/halo3')


def head(rel):
    return subprocess.run(['git', '-C', REPO, 'show', 'HEAD:' + rel], check=True, capture_output=True,
                          text=True).stdout


def sub(s, old, new, count=1, where=''):
    n = s.count(old)
    assert n == count, '%s: expected %d of %r, found %d' % (where, count, old[:70], n)
    return s.replace(old, new)


def write(rel, text, mode=None):
    path = os.path.join(REPO, rel)
    old = open(path, newline='').read() if os.path.exists(path) else None
    if old != text:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        open(path, 'w', newline='').write(text)
        print('wrote', rel)
    if mode is not None:
        os.chmod(path, mode)


def patch(rel, *pairs):
    s = head(rel)
    for pair in pairs:
        old, new = pair[0], pair[1]
        count = pair[2] if len(pair) > 2 else 1
        s = sub(s, old, new, count, rel)
    write(rel, s)


# ---------------------------------------------------------------------------------------------------------------------
# The translator: the structured control-flow walker dispatches to the GLSL backend's hooks too (procedure groups).

patch('port/tools/xenos_spirv/structure.odin',
      ('// The walker is shared by both backends (translate.odin: SPIR-V, hlsl.odin: HLSL for DXIL): it is parametric in the\n'
       '// translator state E (^T or ^H), which has the fields `p` (the program) and `err`, and emits through the hooks below,\n',
       '// The walker is shared by the backends (translate.odin: SPIR-V, hlsl.odin: HLSL, glsl.odin: GLSL ES): it is parametric\n'
       '// in the translator state E (^T, ^H or ^G), which has the fields `p` (the program) and `err`, and emits through the hooks below,\n'),
      ('sw_if_not_begin :: proc{spv_sw_if_not_begin, hlsl_sw_if_not_begin}', 'sw_if_not_begin :: proc{spv_sw_if_not_begin, hlsl_sw_if_not_begin, glsl_sw_if_not_begin}'),
      ('sw_if_end :: proc{spv_sw_if_end, hlsl_sw_if_end}', 'sw_if_end :: proc{spv_sw_if_end, hlsl_sw_if_end, glsl_sw_if_end}'),
      ('sw_if_not_else_begin :: proc{spv_sw_if_not_else_begin, hlsl_sw_if_not_else_begin}',
       'sw_if_not_else_begin :: proc{spv_sw_if_not_else_begin, hlsl_sw_if_not_else_begin, glsl_sw_if_not_else_begin}'),
      ('sw_if_else_middle :: proc{spv_sw_if_else_middle, hlsl_sw_if_else_middle}',
       'sw_if_else_middle :: proc{spv_sw_if_else_middle, hlsl_sw_if_else_middle, glsl_sw_if_else_middle}'),
      ('sw_if_else_end :: proc{spv_sw_if_else_end, hlsl_sw_if_else_end}', 'sw_if_else_end :: proc{spv_sw_if_else_end, hlsl_sw_if_else_end, glsl_sw_if_else_end}'),
      ('sw_loop_begin :: proc{spv_sw_loop_begin, hlsl_sw_loop_begin}', 'sw_loop_begin :: proc{spv_sw_loop_begin, hlsl_sw_loop_begin, glsl_sw_loop_begin}'),
      ('sw_loop_end :: proc{spv_sw_loop_end, hlsl_sw_loop_end}', 'sw_loop_end :: proc{spv_sw_loop_end, hlsl_sw_loop_end, glsl_sw_loop_end}'),
      ('sw_emit_cf :: proc{emit_cf, hlsl_emit_cf}', 'sw_emit_cf :: proc{emit_cf, hlsl_emit_cf, glsl_emit_cf}'))

write('port/tools/xenos_spirv/glsl.odin', r'''package xenos

import "core:fmt"
import "core:strings"

// Xenos microcode -> GLSL ES 3.20 (OpenGL ES 3.2: the Mali-G31 of the H700 handhelds), the third backend of this
// package. It is the HLSL backend (hlsl.odin, hlsl_io.odin) statement for statement: the same operations in the same
// order, the same IEEE choices, the same Meta (which shaderpack --glsl compares field by field with the SPIR-V
// translation's), the same control flow (straight-line `do { } while (false)`, the structured walk of structure.odin,
// or the `while (true) { switch (xe_pc) }` dispatcher). Only the syntax and the binding / interface model differ, as
// GLES needs (the contract, which shader_pack.h version 5 repeats for the backend):
//   - `#version 320 es`, highp float and int; the six constant blocks are std140 uniform blocks with the HLSL cbuffer
//     members, bindings 0-5 (XeSystem, XeFloatVS, XeFloatPS, XeBoolLoop, XeFetch, XeVertexFetch).
//   - Textures: one combined sampler per used (fetch constant, image kind, sampler variant), at the next free unit of
//     the module: `layout(binding = n)` in fragment and compute shaders, `layout(binding = XE_VS_UNIT_n)` (default n)
//     in vertex and tessellation evaluation shaders, so the backend can move them past the fragment shader's units
//     (GLSL ES layout qualifiers take integer literals only, not XE_VS_UNIT_BASE + n). GLSL_Meta.units lists them.
//     GLES samplers have no LOD bias: every fetch adds the fetch constant's (as Vulkan's mipLodBias would).
//   - Vertex fetch: a vfetch whose index is the vertex index the stage input wrote (r0.x untouched since,
//     gl_vertex_index_fetches) reads its element's four raw words from `in uvec4 xe_attr_k` at
//     `layout(location = XE_ATTR_k)` (default k); any other vfetch reads `uniform usamplerBuffer xe_vertex_buffer_k`
//     (R32UI texels) in vertex and tessellation evaluation shaders, or a read-only storage buffer in compute shaders.
//     Both are named by vertex element k: the stream an element reads (XeVertexFetch.element[k].x) is the draw's, so
//     the backend binds element k's stream there and fills that stream's xe_stream[s].x with the byte offset of
//     vertex 0 from the start of what it bound. The words then decode as in HLSL (endian swap, xe_vfetch_decode).
//   - Stage interface: VS / TES outputs and FS inputs are the HLSL slots l0-l27, `xe_l<n>` at
//     `layout(location = XE_LOC_L<n>)`. Unless XE_LINKED is defined every used slot defaults to its ABI location n;
//     with XE_LINKED the backend defines XE_LOC_L<n> (dense, from 0) for exactly the slots the pair connects, and a
//     slot it leaves undefined is disconnected: a VS output becomes a private variable, a FS input reads zero (D3D12's
//     interface reads zero there too; GLES would refuse to link a FS input no VS output feeds).
//   - Position: the final gl_Position is in the GLES backend's convention: y negated (the backend renders D3D's row 0
//     into GL row 0, upside down) and z remapped from D3D's [0, w] to GL's [-w, w] (no clip control in GLES), after the
//     translator's own NDC scale and offset; gl_Position is invariant and computed `precise`. gl_FragCoord.xy is then
//     the D3D pixel position as is, gl_FrontFacing D3D's (the backend flips the front-face winding), and gl_PointCoord.y
//     runs bottom to top in D3D's image (t = 1 - gl_PointCoord.y).
//   - No clip distances (none on the Mali): with XE_USER_CLIP defined, VS / TES write the six user clip plane
//     distances as `xe_clip0` (vec4) and `xe_clip1` (vec2) at XE_LOC_CLIP0 / XE_LOC_CLIP1 (default 28 / 29) and the
//     fragment shader discards a fragment with any distance below zero; without it there is no clipping and no cost.
//   - The alpha test (oC0.a against XeSystem.alpha_test) is compiled when XE_ALPHA_TEST is non-zero (default 1, the
//     dynamic test of the HLSL path); a backend may compile an XE_ALPHA_TEST 0 variant for draws without it, which
//     keeps `discard` (and so Mali's early ZS and forward pixel kill) out of opaque draws, as the SPIR-V path's
//     specialization constant does.
//   - demote is `discard`. Fragment outputs: `layout(location = i) out vec4 xe_color_i`; depth: gl_FragDepth.
//   - The zero rule's test is HLSL's (a == 0 || x == 0); XE_ZERO_RULE_MIN selects the SPIR-V form, min(|a|, |x|) == 0,
//     cheaper on the Mali and the same where its min returns the non-NaN operand (glsl_helpers.odin).
//   - Memexport (the compute model, and pixel shaders): the export ranges are storage buffers at bindings 0-3
//     (XeSystem.memexport_ranges[e].z: the byte offset in the buffer bound at binding e); compute shaders run
//     `local_size_x = 64`.
// The tessellation evaluation model is a GLSL ES 3.2 tessellation evaluation shader (core in ES 3.2); the helpers
// (glsl_helpers.odin) are the tessellation vertex and control shaders and the rectangle-list geometry shader. GLES has
// point sprites (gl_PointSize / gl_PointCoord): no point geometry shader.

GLSL_Result :: struct {
	text:  string,
	meta:  Meta,
	glsl:  GLSL_Meta,
	error: string,
}

// The GLES stage of a module (the Exec_Model values, plus the helper stages).
GLSL_Stage :: enum u8 {
	Vertex       = 0,
	Tess_Control = 1,
	Tess_Eval    = 2,
	Geometry     = 3,
	Fragment     = 4,
	Compute      = 5,
}

// GLSL_Unit.kind: TEX_2D / TEX_3D / TEX_CUBE / TEX_STACKED (a sampler2D / sampler3D / samplerCube / sampler2DArray
// of fetch constant `fetch` with sampler variant `variant`), or one of these (vertex element `fetch`):
GLSL_UNIT_VERTEX_BUFFER :: 4 // usamplerBuffer xe_vertex_buffer_k (vertex / tessellation evaluation)
GLSL_UNIT_STORAGE_VERTEX_BUFFER :: 5 // compute: readonly buffer XeVertexBuffer<k> at storage binding `unit`

GLSL_Unit :: struct {
	kind:    u8,
	fetch:   u8, // texture fetch constant, or the vertex element
	variant: u8, // Sampler_Variant
	unit:    u8, // texture unit n (vertex stages: XE_VS_UNIT_n), or the storage buffer binding
}

// GLSL_Meta.flags
GLSL_FLAG_DEPTH :: 1 // writes gl_FragDepth
GLSL_FLAG_DISCARD :: 2 // can discard (kill instructions; the alpha test when XE_ALPHA_TEST; XE_USER_CLIP)
GLSL_FLAG_POINT_SIZE :: 4 // writes gl_PointSize
GLSL_FLAG_MEMEXPORT :: 8 // storage buffers XeMemexport at bindings 0-3
GLSL_FLAG_ALPHA_TEST :: 16 // has the XE_ALPHA_TEST block (writes color 0)
GLSL_FLAG_USER_CLIP :: 32 // honours XE_USER_CLIP (writes / reads xe_clip0, xe_clip1)
GLSL_FLAG_PARAM_GEN :: 64 // reads gl_FragCoord, gl_FrontFacing and gl_PointCoord (the Xenos param gen)
GLSL_FLAG_VERTEX_ID :: 128 // reads gl_VertexID (+ XeSystem.vertex.x): the vertex index
GLSL_FLAG_TFETCH3D :: 256 // tfetch3D: a 3D and a 2D-array unit per fetch constant, XE_TF<n>_3D / XE_TF<n>_STACKED keep one

// The texture units a module samples at most when the backend keeps one kind of each tfetch3D (XE_TF<n>_3D or
// XE_TF<n>_STACKED); without those defines a tfetch3D's two units are both active.
glsl_active_units :: proc(m: ^GLSL_Meta) -> int {
	n := 0
	for u in m.units {
		if u.kind == GLSL_UNIT_STORAGE_VERTEX_BUFFER {continue}
		if u.kind == TEX_STACKED {
			paired := false
			for v in m.units {if v.kind == TEX_3D && v.fetch == u.fetch {paired = true}}
			if paired {continue}
		}
		n += 1
	}
	return n
}

// What the GLES backend needs to bind a module (shader_pack.h version 5, s_shader_pack_file_glsl_module).
GLSL_Meta :: struct {
	stage:           GLSL_Stage,
	flags:           u32,
	color_outputs:   u32, // bit i: xe_color_i at location i
	outputs:         u32, // interface slots written: bit n = xe_l<n> at XE_LOC_L<n>
	inputs:          u32, // interface slots read
	attributes:      u32, // bit k: vertex element k read through xe_attr_k at XE_ATTR_k
	buffer_elements: u32, // bit k: vertex element k read through xe_vertex_buffer_k / XeVertexBuffer<k>
	units:           [dynamic]GLSL_Unit, // in unit order (storage buffers after the texture units)
}

@(private)
G :: struct {
	c:          ^Container,
	p:          ^Program,
	stage:      Stage,
	model:      Exec_Model,
	meta:       Meta,
	gl:         GLSL_Meta,
	err:        string,
	// text: macro defaults, file-scope declarations (first use order), interface, helper functions, main's body
	defaults:   strings.Builder,
	decls:      strings.Builder,
	iface:      strings.Builder,
	fns:        strings.Builder,
	body:       strings.Builder,
	indent:     int,
	tmp:        int,
	n_regs:     u32,
	mask_pixel_position, mask_pixel_scale: string,
	reg_array:  bool, // aL-relative temp addressing: `vec4 r[64]`, else r0..rN
	int_defs:   map[u32]u32,
	tex:        map[u32]string, // fetch | kind << 8 | variant << 16 -> combined sampler
	vbuf:       map[int]string, // vertex element -> its texture / storage buffer
	attr_fetch: []bool, // per p.instrs index: a vfetch whose index is the vertex index (xe_attr_k)
	instr:      int, // the p.instrs index of the instruction being emitted
	units:      int, // the next texture unit
	ssbos:      int, // the next storage buffer binding (memexport: 0-3)
	structured: bool,
	dispatch:   bool,
	open:       bool, // dispatcher: the current position is reachable (a jump did not just leave it)
	fn_vdecode, fn_mstore, fn_gamma: bool,
}

// ---- text ----

@(private)
gl_line :: proc(g: ^G, f: string, args: ..any) {
	for _ in 0 ..< g.indent {strings.write_byte(&g.body, '\t')}
	fmt.sbprintf(&g.body, f, ..args)
	strings.write_byte(&g.body, '\n')
}

@(private)
gl_open :: proc(g: ^G, f: string, args: ..any) {
	gl_line(g, f, ..args)
	g.indent += 1
}

@(private)
gl_close :: proc(g: ^G, s := "}") {
	g.indent -= 1
	gl_line(g, "%s", s)
}

// a new temporary of type ty holding expr
@(private)
gl_tmp :: proc(g: ^G, ty: string, expr: string) -> string {
	n := fmt.tprintf("t%d", g.tmp)
	g.tmp += 1
	gl_line(g, "%s %s = %s;", ty, n, expr)
	return n
}

// a float literal with exactly the bits of v (as hl_flit; GLSL ES has no implicit conversions, so always a float)
gl_flit :: proc(v: f32) -> string {
	bits := transmute(u32)v
	if bits == 0 {return "0.0"}
	if bits != 0x80000000 && v > -16777216 && v < 16777216 {
		i := i64(v)
		if f32(i) == v {return fmt.tprintf("%d.0", i)}
	}
	return fmt.tprintf("uintBitsToFloat(0x%08Xu)", bits)
}

@(private)
gl_vtype :: proc(n: int) -> string {
	switch n {
	case 1: return "float"
	case 2: return "vec2"
	case 3: return "vec3"
	}
	return "vec4"
}

@(private)
gl_splat :: proc(n: int, v: f32) -> string {
	if n == 1 {return gl_flit(v)}
	return fmt.tprintf("%s(%s)", gl_vtype(n), gl_flit(v))
}

// the GLSL relational function of an HLSL comparison operator (vector operands)
@(private)
gl_relational :: proc(op: string) -> string {
	switch op {
	case "==": return "equal"
	case "!=": return "notEqual"
	case "<": return "lessThan"
	case "<=": return "lessThanEqual"
	case ">": return "greaterThan"
	case ">=": return "greaterThanEqual"
	}
	return "?"
}

// a default for a macro the backend may define (#ifndef NAME / #define NAME value)
@(private)
gl_default :: proc(g: ^G, name: string, value: string) {
	fmt.sbprintf(&g.defaults, "#ifndef %s\n#define %s %s\n#endif\n", name, name, value)
}

// ---- entry ----

translate_glsl :: proc(c: ^Container, p: ^Program, allocator := context.allocator) -> (res: GLSL_Result) {
	context.allocator = allocator
	g: G
	g.c, g.p, g.stage = c, p, c.stage
	g.meta.param_gen = -1
	g.model = exec_model(c, p)
	g.meta.model = g.model
	g.meta.labels = p.has_labels
	g.meta.memexport = p.memexport
	g.meta.kills = p.kills
	g.meta.float_defs = len(c.float_defs)
	for d in c.float_defs {append(&g.meta.defs, d)}
	for v in c.vertex_elements {append(&g.meta.elements, v)}
	// the Meta of the SPIR-V translation (shaderpack compares them), though nothing here uses a device address
	g.meta.uses_bda = (c.stage == .Vertex && p.vfetch_count > 0) || p.memexport
	g.gl.stage = GLSL_Stage(u8(g.model))
	if p.memexport {
		if g.model != .Compute && g.model != .Fragment {
			res.error = "GLES: memexport from a vertex stage (the GLES vertex stages have no storage buffers)"
			return
		}
		g.ssbos = D3D12_MEMEXPORT_BUFFERS
		g.gl.flags |= GLSL_FLAG_MEMEXPORT
	}
	g.int_defs = make(map[u32]u32, 4, context.temp_allocator)
	g.tex = make(map[u32]string, 16, context.temp_allocator)
	g.vbuf = make(map[int]string, 16, context.temp_allocator)
	g.defaults = strings.builder_make(context.temp_allocator)
	g.decls = strings.builder_make(context.temp_allocator)
	g.iface = strings.builder_make(context.temp_allocator)
	g.fns = strings.builder_make(context.temp_allocator)
	g.body = strings.builder_make(context.temp_allocator)
	g.attr_fetch = gl_vertex_index_fetches(p, g.model)
	{
		ids := loop_literal_ids(p)
		defer delete(ids)
		for d, k in c.int_defs {if k < len(ids) {g.int_defs[ids[k]] = d.value}}
	}
	g.n_regs = register_count(c, p)
	g.reg_array = p.temp_rel
	g.meta.registers = int(g.n_regs)
	g.structured = p.has_labels && structure_walk(&g, 0, len(p.cf), false)
	g.dispatch = p.has_labels && !g.structured

	g.indent = 1
	// state
	if g.reg_array {
		gl_line(&g, "vec4 r[%d];", g.n_regs)
		gl_line(&g, "for (int xe_k = 0; xe_k < %d; ++xe_k) r[xe_k] = vec4(0.0);", g.n_regs)
	} else {
		for i in 0 ..< g.n_regs {gl_line(&g, "vec4 r%d = vec4(0.0);", i)}
	}
	gl_line(&g, "float xe_ps = 0.0;")
	gl_line(&g, "bool xe_p0 = false;")
	gl_line(&g, "int xe_a0 = 0;")
	gl_line(&g, "ivec4 xe_aL = ivec4(0);")
	gl_line(&g, "uvec4 xe_lc = uvec4(0u);")
	gl_line(&g, "float xe_lod = 0.0;")
	gl_line(&g, "vec3 xe_grad_h = vec3(0.0);")
	gl_line(&g, "vec3 xe_grad_v = vec3(0.0);")
	switch g.model {
	case .Vertex, .Tess_Eval:
		for i in 0 ..< 16 {gl_line(&g, "vec4 o%d = vec4(0.0);", i)}
		gl_line(&g, "vec4 oPos = vec4(0.0);")
		gl_line(&g, "vec4 oPts = vec4(0.0);")
	case .Fragment:
		for i in 0 ..< 4 {gl_line(&g, "vec4 oC%d = vec4(0.0);", i)}
		gl_line(&g, "vec4 oDepth = vec4(0.0);")
	case .Compute:
	}
	if p.memexport {
		gl_line(&g, "vec4 eA = vec4(0.0);")
		for i in 0 ..< 5 {gl_line(&g, "vec4 eM%d = vec4(0.0);", i)}
		gl_line(&g, "uint xe_em_mask = 0u;")
	}
	if g.dispatch {gl_line(&g, "int xe_pc = 0;")}

	gl_stage_inputs(&g)

	// control flow
	if g.dispatch {
		gl_open(&g, "while (true) {{")
		gl_open(&g, "switch (xe_pc) {{")
		gl_open(&g, "case 0: {{")
		g.open = true
	} else if !g.structured {
		gl_open(&g, "do {{")
	}
	if g.structured {
		if !structure_walk(&g, 0, len(p.cf), true) && g.err == "" {g.err = "internal: the structured control flow did not translate"}
	} else {
		for &cf, ci in p.cf {
			if ci > 0 && g.dispatch && p.labels[ci] {
				// fall into the next case through the loop: pc = ci
				if g.open {
					gl_line(&g, "xe_pc = %d;", ci)
					gl_line(&g, "continue;")
				}
				gl_close(&g)
				gl_open(&g, "case %d: {{", ci)
			}
			g.open = true // (unreachable code after an exec_end / jump runs nowhere)
			glsl_emit_cf(&g, &cf, ci)
			if g.err != "" {break}
		}
	}
	if g.dispatch {
		// the program ran off the end of the control flow: end
		gl_line(&g, "break;")
		gl_close(&g)
		gl_line(&g, "default:")
		gl_line(&g, "\tbreak;")
		gl_close(&g)
		gl_line(&g, "break;")
		gl_close(&g)
	} else if !g.structured {
		gl_close(&g, "} while (false);")
	}
	if p.memexport {gl_memexport_flush(&g)}
	gl_stage_outputs(&g)
	if g.err != "" {
		res.error = g.err
		return
	}
	// texture units the stage samples at most: a tfetch3D's 3D and 2D-array units count once (XE_TF<n>_3D / _STACKED)
	if active := glsl_active_units(&g.gl); active > 16 {
		res.error = fmt.aprintf("GLES: %d texture units (16 per stage)", active)
		return
	}
	res.meta = g.meta
	res.glsl = g.gl
	res.text = gl_assemble(&g, allocator)
	return
}

// One-call entry, as translate_shader.
translate_shader_glsl :: proc(object: []u8, physical: []u8, stage: Stage, allocator := context.allocator, guest_grid: Guest_Grid = {}) -> GLSL_Result {
	c, perr := container_parse(object, physical, stage, allocator)
	if perr != .None {return GLSL_Result{error = "container"}}
	defer container_destroy(&c)
	p, ok := program_build(&c, allocator)
	defer program_destroy(&p)
	if !ok {return GLSL_Result{error = p.error}}
	p.guest_grid = guest_grid
	return translate_glsl(&c, &p, allocator)
}

// Which vfetches read at the vertex index: the vertex model, the index operand r0.x unrelative, and no instruction
// before it (in program order, which is execution order when no jump or loop goes backwards; otherwise no
// instruction at all) writes r0.x or writes any register relatively. With or without index_rounded (the index is an
// integer). These read their element through a vertex attribute.
@(private)
gl_vertex_index_fetches :: proc(p: ^Program, model: Exec_Model) -> []bool {
	res := make([]bool, len(p.instrs), context.temp_allocator)
	if model != .Vertex {return res}
	writes_r0x :: proc(in_: ^Instr) -> bool {
		switch in_.kind {
		case .Alu:
			a := &in_.alu
			if a.is_export {return false}
			if alu_vec_result_mask(a) & 1 != 0 && (a.vec_dest == 0 || a.vec_dest_rel) {return true}
			if alu_sca_result_mask(a) & 1 != 0 && (a.sca_dest == 0 || a.sca_dest_rel) {return true}
		case .Vfetch:
			f := &in_.vf
			return fetch_dst_component(f.dst_swz, 0) != 7 && (f.dst_reg == 0 || f.dst_rel)
		case .Tfetch:
			f := &in_.tf
			if f.op == .Set_Tex_Lod || f.op == .Set_Grad_H || f.op == .Set_Grad_V {return false}
			return fetch_dst_component(f.dst_swz, 0) != 7 && (f.dst_reg == 0 || f.dst_rel)
		}
		return false
	}
	backward := false
	for &cf, ci in p.cf {
		#partial switch cf.op {
		case .Loop_End: backward = true
		case .Cond_Jmp, .Cond_Call: if int(cf.address) <= ci {backward = true}
		}
	}
	written := false
	if backward {
		for &in_ in p.instrs {if writes_r0x(&in_) {written = true}}
	}
	for &in_, i in p.instrs {
		if in_.kind == .Vfetch {
			full := &in_.vf_full
			res[i] = !written && full.src_reg == 0 && !full.src_rel && full.src_swz == 0
		}
		if writes_r0x(&in_) {written = true}
	}
	return res
}

// ---- operands ----

// the register's lvalue
@(private)
gl_reg :: proc(g: ^G, reg: u32, rel: bool) -> string {
	if !g.reg_array {return fmt.tprintf("r%d", min(reg, g.n_regs - 1))}
	if rel {
		i := gl_tmp(g, "int", fmt.tprintf("clamp(%d + xe_aL.x, 0, %d)", reg, g.n_regs - 1))
		return fmt.tprintf("r[%s]", i)
	}
	return fmt.tprintf("r[%d]", reg >= g.n_regs ? g.n_regs - 1 : reg)
}

// the operand's register / constant, unswizzled (a temporary, or an expression free of side effects)
@(private)
gl_operand_raw :: proc(g: ^G, o: ^Operand) -> string {
	if o.is_temp {return gl_tmp(g, "vec4", gl_reg(g, o.reg, o.rel != 0))}
	if o.rel == 0 {
		// the last def of the register wins, as the SPIR-V backend's map
		lit := ""
		for d in g.c.float_defs {
			if d.reg != o.reg {continue}
			lit = fmt.tprintf("uintBitsToFloat(uvec4(0x%08Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu))", d.value[0], d.value[1], d.value[2], d.value[3])
		}
		if lit != "" {return gl_tmp(g, "vec4", lit)}
		return fmt.tprintf("%s[%d]", gl_float_bank(g), o.reg)
	}
	base := o.rel == 2 ? "xe_a0" : "xe_aL.x"
	i := gl_tmp(g, "int", fmt.tprintf("%s + %d", base, i32(o.reg)))
	return gl_tmp(g, "vec4", fmt.tprintf("%s[clamp(%s, 0, 255)]", gl_float_bank(g), i))
}

// the stage's float constants (XeFloatVS / XeFloatPS; glsl_helpers.odin)
@(private)
gl_float_bank :: proc(g: ^G) -> string {
	return g.stage == .Vertex ? "xe_c_vs" : "xe_c_ps"
}

@(private)
gl_modifiers :: proc(v: string, o: ^Operand) -> string {
	r := v
	if o.abs {r = fmt.tprintf("abs(%s)", r)}
	if o.negate {r = fmt.tprintf("-(%s)", r)}
	return r
}

@(private)
gl_operand :: proc(g: ^G, o: ^Operand) -> string {
	raw := gl_operand_raw(g, o)
	v := raw
	if o.swizzle != {0, 1, 2, 3} {v = fmt.tprintf("%s.%s", raw, hl_swizzle_str(o.swizzle))}
	if v == raw && !o.abs && !o.negate && strings.has_prefix(raw, "t") {return raw}
	return gl_tmp(g, "vec4", gl_modifiers(v, o))
}

// scalar component k of the operand's swizzle (scalar ops: k 0 = `a`, 1 = `b`)
@(private)
gl_operand_scalar :: proc(g: ^G, raw: string, o: ^Operand, k: int) -> string {
	return gl_tmp(g, "float", gl_modifiers(hl_comp(raw, u32(o.swizzle[k])), o))
}

// Xenos multiplication: 0 * anything (including inf / NaN) = 0, tested as `a == 0 || x == 0` (as hl_xmul)
@(private)
gl_xmul :: proc(g: ^G, n: int, a, x: string, exact := true) -> string {
	ty := gl_vtype(n)
	prod := gl_tmp(g, ty, fmt.tprintf("%s * %s", a, x))
	if !exact {return prod}
	// the test is the prelude's xe_zero1 / xe_zero4 (XE_ZERO_RULE_MIN chooses its form); a and x are temporaries or
	// their components, safe as macro arguments
	if n == 1 {return gl_tmp(g, ty, fmt.tprintf("xe_zero1(%s, %s) ? 0.0 : %s", a, x, prod))}
	z := gl_tmp(g, "bvec4", fmt.tprintf("xe_zero4(%s, %s)", a, x))
	return gl_tmp(g, ty, fmt.tprintf("mix(%s, vec4(0.0), %s)", prod, z))
}

// x op y ? if_true : if_false, componentwise (mix with a bvec selects without arithmetic)
@(private)
gl_cmp_select :: proc(g: ^G, n: int, op: string, x, y, if_true, if_false: string) -> string {
	if n == 1 {return gl_tmp(g, "float", fmt.tprintf("(%s %s %s) ? %s : %s", x, op, y, if_true, if_false))}
	return gl_tmp(g, gl_vtype(n), fmt.tprintf("mix(%s, %s, %s(%s, %s))", if_false, if_true, gl_relational(op), x, y))
}

@(private)
gl_demote :: proc(g: ^G, cond: string) {
	if g.model != .Fragment {return}
	g.gl.flags |= GLSL_FLAG_DISCARD
	gl_open(g, "if (%s) {{", cond)
	if g.p.memexport {gl_memexport_flush(g)}
	gl_line(g, "discard;")
	gl_close(g)
}

// ---- control flow ----

@(private)
gl_loop_constant :: proc(g: ^G, id_: u32) -> string {
	if v, ok := g.int_defs[id_]; ok {return hl_ulit(v)}
	return fmt.tprintf("xe_i[%d].%s", id_ >> 2, XYZW_STR[id_ & 3])
}

// the cf's condition as a bool expression, "" when unconditional (as hl_condition; the bool constants read the same
// XeBoolLoop block, whose GLSL expression is HLSL's)
@(private)
gl_condition :: proc(g: ^G, cf: ^Cf) -> string {
	#partial switch cf.op {
	case .Cond_Exec, .Cond_Exec_End, .Cond_Exec_Pred_Clean, .Cond_Exec_Pred_Clean_End:
		c := hl_bool_constant(cf.bool_index)
		return cf.condition ? c : fmt.tprintf("!%s", c)
	case .Cond_Exec_Pred, .Cond_Exec_Pred_End:
		return cf.condition ? "xe_p0" : "!xe_p0"
	case .Cond_Jmp, .Cond_Call:
		if cf.unconditional {return ""}
		if cf.predicated {return cf.condition ? "xe_p0" : "!xe_p0"}
		c := hl_bool_constant(cf.bool_index)
		return cf.condition ? c : fmt.tprintf("!%s", c)
	}
	return ""
}

@(private)
gl_goto_pc :: proc(g: ^G, target: u32) {
	gl_line(g, "xe_pc = %d;", target)
	gl_line(g, "continue;")
	g.open = false
}

// the end of the program: out of the dispatcher's switch (then its loop), or out of the straight-line do / while
@(private)
gl_end_program :: proc(g: ^G) {
	gl_line(g, "break;")
	g.open = false
}

glsl_emit_cf :: proc(g: ^G, cf: ^Cf, ci: int) {
	p := g.p
	switch cf.op {
	case .Exec, .Exec_End, .Cond_Exec, .Cond_Exec_End, .Cond_Exec_Pred, .Cond_Exec_Pred_End, .Cond_Exec_Pred_Clean, .Cond_Exec_Pred_Clean_End:
		c := gl_condition(g, cf)
		if c != "" {gl_open(g, "if (%s) {{", c)}
		gl_emit_instrs(g, p.exec_first[ci], int(cf.count))
		if g.err != "" {return}
		// a conditional *_end ends the program only when its condition holds (Xenia ProcessExecInstructionEnd)
		// (structured: nothing executable follows the end, so falling through ends the program)
		if cf_ends_shader(cf.op) && c != "" && !g.structured {gl_end_program(g)}
		if c != "" {gl_close(g); g.open = true}
		if cf_ends_shader(cf.op) && c == "" && !g.structured {gl_end_program(g)}
	case .Loop_Start:
		if !p.has_labels {g.err = "loop without labels"; return}
		push, old_al := gl_loop_push(g, cf)
		gl_open(g, "if (%s == 0u) {{", push.count)
		// skipping the loop pops what was pushed (the loop_end that would pop is jumped over)
		gl_line(g, "xe_lc = %s;", push.old)
		gl_line(g, "xe_aL = %s;", old_al)
		gl_goto_pc(g, cf.address)
		gl_close(g)
		g.open = true
	case .Loop_End:
		if !p.has_labels {g.err = "loop without labels"; return}
		old_lc, count, cont, old_al := gl_loop_end_test(g, cf)
		gl_open(g, "if (%s) {{", cont)
		gl_loop_step(g, cf, old_lc, count, old_al)
		gl_goto_pc(g, cf.address)
		gl_close(g)
		g.open = true
		// leave: pop
		gl_line(g, "xe_lc = uvec4(%s.yzw, 0u);", old_lc)
		gl_line(g, "xe_aL = ivec4(%s.yzw, 0);", old_al)
	case .Cond_Jmp:
		c := gl_condition(g, cf)
		if c == "" {
			gl_goto_pc(g, cf.address)
		} else {
			gl_open(g, "if (%s) {{", c)
			gl_goto_pc(g, cf.address)
			gl_close(g)
			g.open = true
		}
	case .Cond_Call, .Return:
		g.err = "call / return (not used by Halo 3)"
	case .Alloc:
		// every alloc commits the pending eM# (Xenia ProcessAllocInstruction); a new `alloc export` also starts with an
		// invalid eA so a stream that is never addressed writes nothing
		if p.memexport {
			gl_memexport_flush(g)
			if cf.alloc_type == 3 {gl_line(g, "eA = vec4(0.0);")}
		}
	case .Nop, .Mark_Vs_Fetch_Done:
	}
}

// loop_start: push the loop counter (count) and aL (start, or aL itself for a repeat loop)
@(private)
gl_loop_push :: proc(g: ^G, cf: ^Cf) -> (HL_Loop_Push, string) {
	lc := gl_tmp(g, "uint", gl_loop_constant(g, cf.loop_id))
	count := gl_tmp(g, "uint", fmt.tprintf("%s & 0xFFu", lc))
	old_lc := gl_tmp(g, "uvec4", "xe_lc")
	gl_line(g, "xe_lc = uvec4(%s, %s.xyz);", count, old_lc)
	old_al := gl_tmp(g, "ivec4", "xe_aL")
	start := cf.is_repeat ? fmt.tprintf("%s.x", old_al) : fmt.tprintf("int((%s >> 8u) & 0xFFu)", lc)
	gl_line(g, "xe_aL = ivec4(%s, %s.xyz);", start, old_al)
	return HL_Loop_Push{count = count, old = old_lc}, old_al
}

// loop_end's decision: count - 1 != 0 and no predicated break continues the loop
@(private)
gl_loop_end_test :: proc(g: ^G, cf: ^Cf) -> (old_lc, count, cont, old_al: string) {
	old_lc = gl_tmp(g, "uvec4", "xe_lc")
	count = gl_tmp(g, "uint", fmt.tprintf("%s.x - 1u", old_lc))
	again := fmt.tprintf("%s != 0u", count)
	if cf.pred_break {
		brk := cf.condition ? "xe_p0" : "!xe_p0"
		again = fmt.tprintf("(%s) && !(%s)", again, brk)
	}
	cont = gl_tmp(g, "bool", again)
	old_al = gl_tmp(g, "ivec4", "xe_aL")
	return
}

// the loop continues: the counter and aL stepped
@(private)
gl_loop_step :: proc(g: ^G, cf: ^Cf, old_lc, count, old_al: string) {
	gl_line(g, "xe_lc = uvec4(%s, %s.yzw);", count, old_lc)
	lcv := gl_tmp(g, "uint", gl_loop_constant(g, cf.loop_id))
	step := gl_tmp(g, "int", fmt.tprintf("int(%s << 8u) >> 24", lcv)) // bits 16-23, signed
	gl_line(g, "xe_aL = ivec4(%s.x + %s, %s.yzw);", old_al, step, old_al)
}

// ---- the structured control flow hooks (structure.odin) ----

glsl_sw_if_not_begin :: proc(g: ^G, cf: ^Cf) -> Sw_Token {
	gl_open(g, "if (!(%s)) {{", gl_condition(g, cf))
	return {}
}

glsl_sw_if_end :: proc(g: ^G, f: Sw_Token) {gl_close(g)}

glsl_sw_if_not_else_begin :: proc(g: ^G, cf: ^Cf) -> Sw_Token {
	gl_open(g, "if (!(%s)) {{", gl_condition(g, cf))
	return {}
}

glsl_sw_if_else_middle :: proc(g: ^G, f: Sw_Token) {
	g.indent -= 1
	gl_line(g, "}} else {{")
	g.indent += 1
}

glsl_sw_if_else_end :: proc(g: ^G, f: Sw_Token) {gl_close(g)}

// loop_start: as the dispatcher's push, then `if (count == 0) pop else <loop>`
glsl_sw_loop_begin :: proc(g: ^G, cf: ^Cf) -> Sw_Token {
	push, old_al := gl_loop_push(g, cf)
	gl_open(g, "if (%s == 0u) {{", push.count)
	gl_line(g, "xe_lc = %s;", push.old)
	gl_line(g, "xe_aL = %s;", old_al)
	g.indent -= 1
	gl_line(g, "}} else {{")
	g.indent += 1
	gl_open(g, "while (true) {{")
	return {}
}

// loop_end: the dispatcher's decision continues the loop with the counter and aL stepped, or leaves it popping both
glsl_sw_loop_end :: proc(g: ^G, cf: ^Cf, f: Sw_Token) {
	old_lc, count, cont, old_al := gl_loop_end_test(g, cf)
	gl_line(g, "if (!%s) break;", cont)
	gl_loop_step(g, cf, old_lc, count, old_al)
	gl_close(g)
	lc2 := gl_tmp(g, "uvec4", "xe_lc")
	al2 := gl_tmp(g, "ivec4", "xe_aL")
	gl_line(g, "xe_lc = uvec4(%s.yzw, 0u);", lc2)
	gl_line(g, "xe_aL = ivec4(%s.yzw, 0);", al2)
	gl_close(g)
}

// ---- instructions ----

@(private)
gl_emit_instr_body :: proc(g: ^G, in_: ^Instr) {
	switch in_.kind {
	case .Alu: gl_emit_alu(g, &in_.alu)
	case .Vfetch: gl_emit_vfetch(g, in_)
	case .Tfetch: gl_emit_tfetch(g, in_)
	}
}

// The instructions of an exec in order; a run predicated on the same p0 value shares one `if` (as hl_emit_instrs).
@(private)
gl_emit_instrs :: proc(g: ^G, first, count: int) {
	k := 0
	for k < count {
		in_ := &g.p.instrs[first + k]
		predicated, condition := instr_predicate(in_)
		if !predicated {
			g.instr = first + k
			gl_emit_instr_body(g, in_)
			k += 1
		} else {
			gl_open(g, "if (%sxe_p0) {{", condition ? "" : "!")
			for k < count {
				run := &g.p.instrs[first + k]
				p2, c2 := instr_predicate(run)
				if !p2 || c2 != condition {break}
				g.instr = first + k
				gl_emit_instr_body(g, run)
				k += 1
				if instr_writes_predicate(run) || g.err != "" {break}
			}
			gl_close(g)
		}
		if g.err != "" {return}
	}
}

// the components of mask as a swizzle ("xz")
@(private)
gl_mask_str :: proc(mask: u32) -> string {
	sb := strings.builder_make(context.temp_allocator)
	c := XYZW_STR
	for k in u32(0) ..< 4 {if mask & (1 << k) != 0 {strings.write_string(&sb, c[k])}}
	return strings.to_string(sb)
}

// write `value` (a vec4) into the components of `mask` of the lvalue
@(private)
gl_store_masked :: proc(g: ^G, lv: string, value: string, mask: u32) {
	if mask == 0 {return}
	if mask == 0xf {gl_line(g, "%s = %s;", lv, value); return}
	m := gl_mask_str(mask)
	gl_line(g, "%s.%s = %s.%s;", lv, m, value, m)
}

// write the scalar `value` into the components of `mask` (a splat)
@(private)
gl_store_splat :: proc(g: ^G, lv: string, value: string, mask: u32) {
	if mask == 0 {return}
	if mask == 0xf {gl_line(g, "%s = vec4(%s);", lv, value); return}
	m := gl_mask_str(mask)
	if len(m) == 1 {
		gl_line(g, "%s.%s = %s;", lv, m, value)
	} else {
		gl_line(g, "%s.%s = %s(%s);", lv, m, gl_vtype(len(m)), value)
	}
}

@(private)
gl_emit_alu :: proc(g: ^G, a: ^Alu) {
	// all sources are read before any result is written (co-issue)
	nv := int(vec_op_operands[a.vec_op])
	vm := alu_vec_result_mask(a)
	sm := alu_sca_result_mask(a)
	c0 := alu_const0_mask(a)
	c1 := alu_const1_mask(a)
	vec_state := a.vec_op == .Max_A || (a.vec_op >= .Setp_Eq_Push && a.vec_op <= .Setp_Ge_Push) || (a.vec_op >= .Kill_Eq && a.vec_op <= .Kill_Ne)
	vres := ""
	if vm != 0 || vec_state {
		src: [3]string
		for i in 0 ..< nv {src[i] = gl_operand(g, &a.vec_src[i])}
		vres = gl_vector_op(g, a, src)
		if vres != "" && a.vec_clamp {vres = gl_tmp(g, "vec4", fmt.tprintf("xe_sat(%s)", vres))}
	}
	sres := "" // scalar result (float)
	if a.sca_op != .Retain_Prev {
		sres = gl_scalar_op(g, a)
		if sres != "" {
			gl_line(g, "xe_ps = %s;", sres) // the previous scalar is the unclamped result (Xenia)
			if a.sca_clamp {sres = gl_tmp(g, "float", fmt.tprintf("xe_sat(%s)", sres))}
		}
	} else if sm != 0 {
		sres = gl_tmp(g, "float", "xe_ps")
		if a.sca_clamp {sres = gl_tmp(g, "float", fmt.tprintf("xe_sat(%s)", sres))}
	}
	if g.err != "" {return}
	if a.is_export {
		// the float constant holding a memexport stream constant (as emit_alu)
		if a.vec_dest == EXPORT_ADDRESS && g.p.memexport {
			for i := nv - 1; i >= 0; i -= 1 {
				o := &a.vec_src[i]
				if o.is_temp || o.rel != 0 {continue}
				found := false
				for r in g.meta.memexport_streams {if r == o.reg {found = true}}
				if !found {append(&g.meta.memexport_streams, o.reg)}
				break
			}
		}
		lv := gl_export_lvalue(g, a.vec_dest)
		if lv == "" {return}
		if vres != "" {gl_store_masked(g, lv, vres, vm)}
		if sres != "" && sm != 0 {gl_store_splat(g, lv, sres, sm)}
		if c0 != 0 {gl_store_splat(g, lv, "0.0", c0)}
		if c1 != 0 {gl_store_splat(g, lv, "1.0", c1)}
		if a.vec_dest >= EXPORT_DATA0 && a.vec_dest <= EXPORT_DATA0 + 4 && g.p.memexport {
			gl_line(g, "xe_em_mask = xe_em_mask | %s;", hl_ulit(1 << (a.vec_dest - EXPORT_DATA0)))
		}
		return
	}
	if vres != "" && vm != 0 {gl_store_masked(g, gl_reg(g, a.vec_dest, a.vec_dest_rel), vres, vm)}
	if sres != "" && sm != 0 {gl_store_splat(g, gl_reg(g, a.sca_dest, a.sca_dest_rel), sres, sm)}
}

// the export register's variable ("" for none), recording the outputs in the meta as export_ptr does
@(private)
gl_export_lvalue :: proc(g: ^G, reg: u32) -> string {
	switch {
	case reg == EXPORT_ADDRESS:
		return g.p.memexport ? "eA" : ""
	case reg >= EXPORT_DATA0 && reg <= EXPORT_DATA0 + 4:
		return g.p.memexport ? fmt.tprintf("eM%d", reg - EXPORT_DATA0) : ""
	}
	switch g.model {
	case .Vertex, .Tess_Eval:
		if reg < 16 {return fmt.tprintf("o%d", reg)}
		if reg == EXPORT_VS_POSITION {return "oPos"}
		if reg == EXPORT_VS_POINT_SIZE {g.meta.point_size = true; return "oPts"}
	case .Fragment:
		if reg < 4 {g.meta.color_outputs |= 1 << reg; return fmt.tprintf("oC%d", reg)}
		if reg == EXPORT_PS_DEPTH {g.meta.depth_output = true; return "oDepth"}
	case .Compute:
	}
	return ""
}

@(private)
gl_vector_op :: proc(g: ^G, a: ^Alu, s: [3]string) -> string {
	one4 := gl_splat(4, 1)
	zero4 := gl_splat(4, 0)
	switch a.vec_op {
	case .Add: return gl_tmp(g, "vec4", fmt.tprintf("%s + %s", s[0], s[1]))
	case .Mul: return gl_xmul(g, 4, s[0], s[1], zero_rule(g.c.float_defs[:], &a.vec_src[0], &a.vec_src[1]))
	case .Mad:
		m := gl_xmul(g, 4, s[0], s[1], zero_rule(g.c.float_defs[:], &a.vec_src[0], &a.vec_src[1]))
		return gl_tmp(g, "vec4", fmt.tprintf("%s + %s", m, s[2]))
	case .Max: return gl_cmp_select(g, 4, ">=", s[0], s[1], s[0], s[1])
	case .Min: return gl_cmp_select(g, 4, "<", s[0], s[1], s[0], s[1])
	case .Seq: return gl_cmp_select(g, 4, "==", s[0], s[1], one4, zero4)
	case .Sgt: return gl_cmp_select(g, 4, ">", s[0], s[1], one4, zero4)
	case .Sge: return gl_cmp_select(g, 4, ">=", s[0], s[1], one4, zero4)
	case .Sne: return gl_cmp_select(g, 4, "!=", s[0], s[1], one4, zero4)
	case .Frc: return gl_tmp(g, "vec4", fmt.tprintf("fract(%s)", s[0]))
	case .Trunc: return gl_tmp(g, "vec4", fmt.tprintf("trunc(%s)", s[0]))
	case .Floor: return gl_tmp(g, "vec4", fmt.tprintf("floor(%s)", s[0]))
	case .Cnd_Eq: return gl_cmp_select(g, 4, "==", s[0], zero4, s[1], s[2])
	case .Cnd_Ge: return gl_cmp_select(g, 4, ">=", s[0], zero4, s[1], s[2])
	case .Cnd_Gt: return gl_cmp_select(g, 4, ">", s[0], zero4, s[1], s[2])
	case .Dp4, .Dp3, .Dp2_Add:
		n := a.vec_op == .Dp4 ? 4 : (a.vec_op == .Dp3 ? 3 : 2)
		prod := gl_xmul(g, 4, s[0], s[1], zero_rule(g.c.float_defs[:], &a.vec_src[0], &a.vec_src[1]))
		sum := gl_tmp(g, "float", hl_comp(prod, 0))
		for k in 1 ..< n {sum = gl_tmp(g, "float", fmt.tprintf("%s + %s", sum, hl_comp(prod, u32(k))))}
		if a.vec_op == .Dp2_Add {sum = gl_tmp(g, "float", fmt.tprintf("%s + %s", sum, hl_comp(s[2], 0)))}
		return gl_tmp(g, "vec4", fmt.tprintf("vec4(%s)", sum))
	case .Cube:
		// operand 0: x = src.z, y = src.w, z = src.x (Xenia ProcessVectorAluOperation kCube)
		x := gl_tmp(g, "float", hl_comp(s[0], 2))
		y := gl_tmp(g, "float", hl_comp(s[0], 3))
		z := gl_tmp(g, "float", hl_comp(s[0], 0))
		ax := gl_tmp(g, "float", fmt.tprintf("abs(%s)", x))
		ay := gl_tmp(g, "float", fmt.tprintf("abs(%s)", y))
		az := gl_tmp(g, "float", fmt.tprintf("abs(%s)", z))
		nx := gl_tmp(g, "float", fmt.tprintf("-%s", x))
		ny := gl_tmp(g, "float", fmt.tprintf("-%s", y))
		nz := gl_tmp(g, "float", fmt.tprintf("-%s", z))
		is_z := gl_tmp(g, "bool", fmt.tprintf("(%s >= %s) && (%s >= %s)", az, ax, az, ay))
		is_y := gl_tmp(g, "bool", fmt.tprintf("%s >= %s", ay, ax))
		zneg := gl_tmp(g, "bool", fmt.tprintf("%s < 0.0", z))
		yneg := gl_tmp(g, "bool", fmt.tprintf("%s < 0.0", y))
		xneg := gl_tmp(g, "bool", fmt.tprintf("%s < 0.0", x))
		sel :: proc(g: ^G, c, x, y: string) -> string {return gl_tmp(g, "float", fmt.tprintf("%s ? %s : %s", c, x, y))}
		// z major: (-y, z<0 ? -x : x, z, z<0 ? 5 : 4)
		zr := [4]string{ny, sel(g, zneg, nx, x), z, sel(g, zneg, "5.0", "4.0")}
		// y major: (y<0 ? -z : z, x, y, y<0 ? 3 : 2)
		yr := [4]string{sel(g, yneg, nz, z), x, y, sel(g, yneg, "3.0", "2.0")}
		// x major: (-y, x<0 ? z : -z, x, x<0 ? 1 : 0)
		xr := [4]string{ny, sel(g, xneg, z, nz), x, sel(g, xneg, "1.0", "0.0")}
		r: [4]string
		for k in 0 ..< 4 {r[k] = sel(g, is_z, zr[k], sel(g, is_y, yr[k], xr[k]))}
		r[2] = gl_tmp(g, "float", fmt.tprintf("%s * 2.0", r[2]))
		return gl_tmp(g, "vec4", fmt.tprintf("vec4(%s, %s, %s, %s)", r[0], r[1], r[2], r[3]))
	case .Max4:
		m := gl_tmp(g, "float", hl_comp(s[0], 0))
		for k in u32(1) ..< 4 {m = gl_tmp(g, "float", fmt.tprintf("max(%s, %s)", m, hl_comp(s[0], k)))}
		return gl_tmp(g, "vec4", fmt.tprintf("vec4(%s)", m))
	case .Setp_Eq_Push, .Setp_Ne_Push, .Setp_Gt_Push, .Setp_Ge_Push:
		ops := [4]string{"==", "!=", ">", ">="}
		op := ops[int(a.vec_op) - int(Vec_Op.Setp_Eq_Push)]
		gl_line(g, "xe_p0 = (%s == 0.0) && (%s %s 0.0);", hl_comp(s[0], 3), hl_comp(s[1], 3), op)
		c := gl_tmp(g, "bool", fmt.tprintf("(%s == 0.0) && (%s %s 0.0)", hl_comp(s[0], 0), hl_comp(s[1], 0), op))
		v := gl_tmp(g, "float", fmt.tprintf("(%s ? -1.0 : %s) + 1.0", c, hl_comp(s[0], 0)))
		return gl_tmp(g, "vec4", fmt.tprintf("vec4(%s)", v))
	case .Kill_Eq, .Kill_Gt, .Kill_Ge, .Kill_Ne:
		ops := [4]string{"==", ">", ">=", "!="}
		c := gl_tmp(g, "bool", fmt.tprintf("any(%s(%s, %s))", gl_relational(ops[int(a.vec_op) - int(Vec_Op.Kill_Eq)]), s[0], s[1]))
		gl_demote(g, c)
		return gl_tmp(g, "vec4", fmt.tprintf("vec4(%s ? 1.0 : 0.0)", c))
	case .Dst:
		y := gl_xmul(g, 1, hl_comp(s[0], 1), hl_comp(s[1], 1))
		return gl_tmp(g, "vec4", fmt.tprintf("vec4(1.0, %s, %s, %s)", y, hl_comp(s[0], 2), hl_comp(s[1], 3)))
	case .Max_A:
		fl := gl_tmp(g, "float", fmt.tprintf("floor(%s + 0.5)", hl_comp(s[0], 3)))
		gl_line(g, "xe_a0 = int(clamp(%s, -256.0, 255.0));", fl)
		return gl_cmp_select(g, 4, ">=", s[0], s[1], s[0], s[1])
	case .Op30, .Op31:
		return ""
	}
	return ""
}

@(private)
gl_scalar_op :: proc(g: ^G, a: ^Alu) -> string {
	av, bv: string
	if a.sca_src_count == 1 {
		raw := gl_operand_raw(g, &a.sca_src[0])
		av = gl_operand_scalar(g, raw, &a.sca_src[0], 0)
		if sca_op_operands[a.sca_op] == 2 {bv = gl_operand_scalar(g, raw, &a.sca_src[0], 1)}
	} else if a.sca_src_count == 2 {
		av = gl_operand_scalar(g, gl_operand_raw(g, &a.sca_src[0]), &a.sca_src[0], 0)
		bv = gl_operand_scalar(g, gl_operand_raw(g, &a.sca_src[1]), &a.sca_src[1], 0)
	}
	f :: proc(g: ^G, e: string, args: ..any) -> string {return gl_tmp(g, "float", fmt.tprintf(e, ..args))}
	ps :: proc(g: ^G) -> string {return gl_tmp(g, "float", "xe_ps")}
	FLT_MAX :: f32(3.4028234663852886e38)
	// infinities are tested with isinf: GLSL ES leaves uintBitsToFloat of an infinity's bits unspecified
	switch a.sca_op {
	case .Adds: return f(g, "%s + %s", av, bv)
	case .Adds_Prev: return f(g, "%s + %s", av, ps(g))
	case .Muls: return gl_xmul(g, 1, av, bv)
	case .Muls_Prev: return gl_xmul(g, 1, av, ps(g))
	case .Muls_Prev2:
		// Xenia: -FLT_MAX unless ps != -FLT_MAX, ps and b finite, and b > 0; then a * ps
		pv := ps(g)
		nmax := gl_flit(-FLT_MAX)
		c := gl_tmp(g, "bool", fmt.tprintf("(%s != %s) && (-abs(%s) >= %s)", pv, nmax, pv, nmax))
		c = gl_tmp(g, "bool", fmt.tprintf("%s && ((-abs(%s) >= %s) && (%s > 0.0))", c, bv, nmax, bv))
		x := a.sca_src[0].swizzle[0] == a.sca_src[0].swizzle[1] ? bv : av
		m := gl_xmul(g, 1, x, pv)
		return f(g, "%s ? %s : %s", c, m, nmax)
	case .Maxs: return f(g, "(%s >= %s) ? %s : %s", av, bv, av, bv)
	case .Mins: return f(g, "(%s < %s) ? %s : %s", av, bv, av, bv)
	case .Seqs: return f(g, "(%s == 0.0) ? 1.0 : 0.0", av)
	case .Sgts: return f(g, "(%s > 0.0) ? 1.0 : 0.0", av)
	case .Sges: return f(g, "(%s >= 0.0) ? 1.0 : 0.0", av)
	case .Snes: return f(g, "(%s != 0.0) ? 1.0 : 0.0", av)
	case .Frcs: return f(g, "fract(%s)", av)
	case .Truncs: return f(g, "trunc(%s)", av)
	case .Floors: return f(g, "floor(%s)", av)
	case .Exp: return f(g, "exp2(%s)", av)
	case .Log: return f(g, "log2(%s)", av)
	case .Logc:
		r := f(g, "log2(%s)", av)
		return f(g, "(isinf(%s) && (%s < 0.0)) ? %s : %s", r, r, gl_flit(-FLT_MAX), r)
	case .Rcp: return f(g, "1.0 / %s", av)
	case .Rcpc, .Rsqc:
		r := a.sca_op == .Rcpc ? f(g, "1.0 / %s", av) : f(g, "inversesqrt(%s)", av)
		r = f(g, "(isinf(%s) && (%s < 0.0)) ? %s : %s", r, r, gl_flit(-FLT_MAX), r)
		return f(g, "(isinf(%s) && (%s > 0.0)) ? %s : %s", r, r, gl_flit(FLT_MAX), r)
	case .Rcpf, .Rsqf:
		r := a.sca_op == .Rcpf ? f(g, "1.0 / %s", av) : f(g, "inversesqrt(%s)", av)
		r = f(g, "(isinf(%s) && (%s > 0.0)) ? 0.0 : %s", r, r, r)
		return f(g, "(isinf(%s) && (%s < 0.0)) ? %s : %s", r, r, gl_flit(-0.0), r)
	case .Rsq: return f(g, "inversesqrt(%s)", av)
	case .Max_As, .Max_Asf:
		addr := a.sca_op == .Max_As ? f(g, "%s + 0.5", av) : av
		gl_line(g, "xe_a0 = int(clamp(floor(%s), 0.0, 255.0));", addr)
		return f(g, "(%s >= %s) ? %s : %s", av, bv, av, bv)
	case .Subs: return f(g, "%s - %s", av, bv)
	case .Subs_Prev: return f(g, "%s - %s", av, ps(g))
	case .Setp_Eq, .Setp_Ne, .Setp_Gt, .Setp_Ge:
		ops := [4]string{"==", "!=", ">", ">="}
		pr := gl_tmp(g, "bool", fmt.tprintf("%s %s 0.0", av, ops[int(a.sca_op) - int(Sca_Op.Setp_Eq)]))
		gl_line(g, "xe_p0 = %s;", pr)
		return f(g, "%s ? 0.0 : 1.0", pr)
	case .Setp_Inv:
		pr := gl_tmp(g, "bool", fmt.tprintf("%s == 1.0", av))
		gl_line(g, "xe_p0 = %s;", pr)
		inner := f(g, "(%s == 0.0) ? 1.0 : %s", av, av)
		return f(g, "%s ? 0.0 : %s", pr, inner)
	case .Setp_Pop:
		m := f(g, "%s - 1.0", av)
		pr := gl_tmp(g, "bool", fmt.tprintf("%s <= 0.0", m))
		gl_line(g, "xe_p0 = %s;", pr)
		return f(g, "%s ? 0.0 : %s", pr, m)
	case .Setp_Clr:
		gl_line(g, "xe_p0 = false;")
		return gl_flit(FLT_MAX)
	case .Setp_Rstr:
		pr := gl_tmp(g, "bool", fmt.tprintf("%s == 0.0", av))
		gl_line(g, "xe_p0 = %s;", pr)
		return f(g, "%s ? 0.0 : %s", pr, av)
	case .Kills_Eq, .Kills_Gt, .Kills_Ge, .Kills_Ne, .Kills_One:
		ops := [5]string{"==", ">", ">=", "!=", "=="}
		c := gl_tmp(g, "bool", fmt.tprintf("%s %s %s", av, ops[int(a.sca_op) - int(Sca_Op.Kills_Eq)], a.sca_op == .Kills_One ? "1.0" : "0.0"))
		gl_demote(g, c)
		return f(g, "%s ? 1.0 : 0.0", c)
	case .Sqrt: return f(g, "sqrt(%s)", av)
	case .Mulsc0, .Mulsc1: return gl_xmul(g, 1, av, bv)
	case .Addsc0, .Addsc1: return f(g, "%s + %s", av, bv)
	case .Subsc0, .Subsc1: return f(g, "%s - %s", av, bv)
	case .Sin: return f(g, "sin(%s)", av)
	case .Cos: return f(g, "cos(%s)", av)
	case .Retain_Prev: return ""
	case .Op41, .Op51, .Op52, .Op53, .Op54, .Op55, .Op56, .Op57, .Op58, .Op59, .Op60, .Op61, .Op62, .Op63:
		return "0.0"
	}
	return ""
}

// fetch destination swizzle: 0-3 component, 4 zero, 5 one, 6 (invalid) zero, 7 keep (as store_fetch_result)
@(private)
gl_store_fetch_result :: proc(g: ^G, dst: u32, rel: bool, dst_swz: u32, value: string) {
	mask: u32
	comps: [4]string
	for k in u32(0) ..< 4 {
		s := fetch_dst_component(dst_swz, k)
		switch s {
		case 0 ..= 3: comps[k] = hl_comp(value, s); mask |= 1 << k
		case 5: comps[k] = "1.0"; mask |= 1 << k
		case 7: comps[k] = "0.0"
		case: comps[k] = "0.0"; mask |= 1 << k
		}
	}
	if mask == 0 {return}
	v := gl_tmp(g, "vec4", fmt.tprintf("vec4(%s, %s, %s, %s)", comps[0], comps[1], comps[2], comps[3]))
	gl_store_masked(g, gl_reg(g, dst, rel), v, mask)
}
''')
write('port/tools/xenos_spirv/glsl_io.odin', r'''package xenos

import "core:fmt"
import "core:strings"

// GLSL ES backend: stage interface, vertex fetch, texture fetch, memory export and the module text. Each procedure is
// the GLSL form of the hlsl_io.odin procedure of the same name with the gl_ prefix (and so of io.odin's).

// ---- stage interface ----

// The declaration of interface slot `loc` (ABI location, HLSL slot l<loc>): connected at XE_LOC_L<loc> when that is
// defined (by default unless XE_LINKED), else a private variable (VS: written, never read) or zero (FS).
@(private)
gl_interface_slot :: proc(g: ^G, loc: u32, output: bool, usage: Decl_Usage, index: u32) {
	fmt.sbprintf(&g.defaults, "#if !defined(XE_LINKED) && !defined(XE_LOC_L%d)\n#define XE_LOC_L%d %d\n#endif\n", loc, loc, loc)
	fmt.sbprintf(&g.iface, "#ifdef XE_LOC_L%d\nlayout(location = XE_LOC_L%d) %s highp vec4 xe_l%d; // %v%d\n#else\n", loc, loc, output ? "out" : "in", loc, usage, index)
	if output {
		fmt.sbprintf(&g.iface, "highp vec4 xe_l%d; // not read by the linked fragment shader\n#endif\n", loc)
	} else {
		fmt.sbprintf(&g.iface, "const highp vec4 xe_l%d = vec4(0.0); // not written by the linked vertex shader\n#endif\n", loc)
	}
}

// The user clip distances (XE_USER_CLIP), as the stage's outputs or inputs.
@(private)
gl_interface_clip :: proc(g: ^G, output: bool) {
	g.gl.flags |= GLSL_FLAG_USER_CLIP
	strings.write_string(&g.defaults, "#if !defined(XE_LINKED) && !defined(XE_LOC_CLIP0)\n#define XE_LOC_CLIP0 28\n#define XE_LOC_CLIP1 29\n#endif\n")
	dir := output ? "out" : "in"
	fmt.sbprintf(&g.iface, "#ifdef XE_USER_CLIP\nlayout(location = XE_LOC_CLIP0) %s highp vec4 xe_clip0; // user clip planes 0-3\nlayout(location = XE_LOC_CLIP1) %s highp vec2 xe_clip1; // 4-5\n#endif\n", dir, dir)
}

@(private)
gl_stage_inputs :: proc(g: ^G) {
	switch g.model {
	case .Vertex:
		// gl_VertexID includes the draw's base vertex (as Vulkan's gl_VertexIndex); XeSystem.vertex.x is added as in
		// the other backends (the backend leaves it 0 when it draws with a base vertex)
		g.gl.flags |= GLSL_FLAG_VERTEX_ID
		idx := gl_tmp(g, "int", "gl_VertexID + int(xe_vertex.x)")
		gl_line(g, "%s = vec4(float(%s), 0.0, 0.0, 0.0);", gl_reg(g, 0, false), idx)
	case .Tess_Eval:
		// gl_TessCoord.xyz -> r0.zyx (Xenia, both backends)
		gl_line(g, "%s = vec4(gl_TessCoord.z, gl_TessCoord.y, gl_TessCoord.x, 1.0);", gl_reg(g, 0, false))
		patch := gl_tmp(g, "float", "float(gl_PrimitiveID + int(xe_vertex.x))")
		if g.n_regs > 1 {gl_line(g, "%s = vec4(%s, 0.0, 0.0, 0.0);", gl_reg(g, 1, false), patch)}
	case .Compute:
		x := gl_tmp(g, "uint", "gl_GlobalInvocationID.x")
		gl_line(g, "if (%s >= xe_vertex.z) return;", x)
		idx := gl_tmp(g, "uint", fmt.tprintf("%s + xe_vertex.y", x))
		gl_line(g, "%s = vec4(float(%s), 0.0, 0.0, 0.0);", gl_reg(g, 0, false), idx)
	case .Fragment:
		// user clip planes: the interpolated distances, discarded below zero (GLES has no clip distances)
		gl_interface_clip(g, false)
		strings.write_string(&g.body, "#ifdef XE_USER_CLIP\n")
		gl_line(g, "if (any(lessThan(xe_clip0, vec4(0.0))) || any(lessThan(xe_clip1, vec2(0.0)))) discard;")
		strings.write_string(&g.body, "#endif\n")
		used: u32
		for v in g.c.interpolators {
			loc := interface_location(v.usage, v.index)
			if used & (1 << loc) != 0 || v.reg >= g.n_regs {continue}
			used |= 1 << loc
			if loc >= HLSL_INTERFACE_SLOTS {
				g.err = fmt.tprintf("GLES interface: location %d (%v%d) has no slot", loc, v.usage, v.index)
				return
			}
			gl_interface_slot(g, loc, false, v.usage, v.index)
			gl_line(g, "%s = xe_l%d; // %v%d", gl_reg(g, v.reg, false), loc, v.usage, v.index)
		}
		g.meta.ps_inputs = used
		g.gl.inputs = used
		// param gen (the Xenos PsParamGen: VPOS / VFACE / SPRITETEXCOORD) into the register after the interpolators
		pg := u32(len(g.c.interpolators))
		if pg < g.n_regs {
			g.meta.param_gen = int(pg)
			g.gl.flags |= GLSL_FLAG_PARAM_GEN
			// gl_FragCoord.xy is the D3D pixel position (the backend renders upside down: the GL row is the D3D row)
			pos := gl_tmp(g, "vec4", "gl_FragCoord")
			fl := gl_tmp(g, "vec2", fmt.tprintf("floor(%s.xy)", pos))
			pgv := gl_tmp(g, "vec2", fmt.tprintf("(%s * xe_pixel_scale.xy) + xe_pixel_scale.zw", fl))
			if param_gen_centred(g.p, pg) {
				// HALO3_RES_SCALE: the host pixel's centre less half a guest pixel (param_gen_centred)
				hh := gl_tmp(g, "vec2", "(xe_pixel_scale.xy * 0.5) - vec2(0.5)")
				pgv = gl_tmp(g, "vec2", fmt.tprintf("max(%s + %s, vec2(0.0))", pgv, hh))
			}
			if g.p.guest_grid.sampler_mask != 0 {
				g.mask_pixel_scale = gl_tmp(g, "float", "xe_pixel_scale.x * xe_ndc_scale.w")
				g.mask_pixel_position = gl_tmp(g, "vec2", fmt.tprintf("max(%s * xe_ndc_scale.w + (xe_ndc_scale.w - 1.0) * 0.5, vec2(0.0))", pgv))
			}
			pgv = gl_tmp(g, "vec2", fmt.tprintf("abs(%s)", pgv))
			point := gl_tmp(g, "bool", fmt.tprintf("(xe_alpha_test.z & %s) != 0u", hl_ulit(SYS_FLAG_POINT_PRIMITIVE)))
			// GLES rasterizes points front-facing, as Vulkan
			back := gl_tmp(g, "bool", fmt.tprintf("!gl_FrontFacing && !%s", point))
			gx := gl_tmp(g, "uint", fmt.tprintf("floatBitsToUint(%s.x)", pgv))
			gx = gl_tmp(g, "uint", fmt.tprintf("%s ? (%s | 0x80000000u) : %s", back, gx, gx))
			gy := gl_tmp(g, "uint", fmt.tprintf("floatBitsToUint(%s.y)", pgv))
			gy = gl_tmp(g, "uint", fmt.tprintf("%s ? (%s | 0x80000000u) : %s", point, gy, gy))
			// the sprite coordinates, t top to bottom in the D3D image: gl_PointCoord.t runs the other way here (its
			// origin is the top of the GL window, the bottom of the upside-down image); undefined for other
			// primitives, selected away
			pc := gl_tmp(g, "vec2", "clamp(vec2(gl_PointCoord.x, 1.0 - gl_PointCoord.y), vec2(0.0), vec2(1.0))")
			ps := gl_tmp(g, "float", fmt.tprintf("%s ? %s.x : 0.0", point, pc))
			pt := gl_tmp(g, "float", fmt.tprintf("%s ? %s.y : 0.0", point, pc))
			gl_line(g, "%s = vec4(uintBitsToFloat(%s), uintBitsToFloat(%s), %s, %s);", gl_reg(g, pg, false), gx, gy, ps, pt)
		}
	}
}

@(private)
gl_stage_outputs :: proc(g: ^G) {
	switch g.model {
	case .Vertex, .Tess_Eval:
		pos := gl_tmp(g, "vec4", "oPos")
		w := gl_tmp(g, "float", fmt.tprintf("%s.w", pos))
		gl_line(g, "precise vec4 xe_position = (%s * xe_ndc_scale) + (xe_ndc_offset * %s);", pos, w)
		gl_line(g, "xe_position.w = %s;", w)
		// user clip planes (as the SPIR-V ClipDistance): a disabled plane is zero, distance 0, never clipped
		gl_interface_clip(g, true)
		strings.write_string(&g.body, "#ifdef XE_USER_CLIP\n")
		gl_line(g, "xe_clip0 = vec4(dot(xe_position, xe_clip_planes[0]), dot(xe_position, xe_clip_planes[1]), dot(xe_position, xe_clip_planes[2]), dot(xe_position, xe_clip_planes[3]));")
		gl_line(g, "xe_clip1 = vec2(dot(xe_position, xe_clip_planes[4]), dot(xe_position, xe_clip_planes[5]));")
		strings.write_string(&g.body, "#endif\n")
		if g.meta.point_size && g.model == .Vertex {
			// the host point diameter in host pixels (as PointSize); a tessellation evaluation shader would need
			// EXT_tessellation_point_size for it (none writes one)
			g.gl.flags |= GLSL_FLAG_POINT_SIZE
			s := gl_tmp(g, "float", "clamp(oPts.x, xe_point.x, xe_point.y)")
			gl_line(g, "gl_PointSize = %s / xe_pixel_scale.x;", s)
		}
		used: u32
		for v in g.c.interpolators {
			loc := interface_location(v.usage, v.index)
			if used & (1 << loc) != 0 || v.reg >= 16 {continue}
			used |= 1 << loc
			if loc >= HLSL_INTERFACE_SLOTS {
				g.err = fmt.tprintf("GLES interface: location %d (%v%d) has no slot", loc, v.usage, v.index)
				return
			}
			gl_interface_slot(g, loc, true, v.usage, v.index)
			gl_line(g, "xe_l%d = o%d; // %v%d", loc, v.reg, v.usage, v.index)
		}
		g.meta.vs_outputs = used
		g.gl.outputs = used
		// the GLES backend's convention: y negated, z from D3D's [0, w] to GL's [-w, w]
		gl_line(g, "precise vec4 xe_gl_position = vec4(xe_position.x, -xe_position.y, (xe_position.z * 2.0) - xe_position.w, xe_position.w);")
		gl_line(g, "gl_Position = xe_gl_position;")
	case .Fragment:
		if g.meta.color_outputs & 1 != 0 {
			// alpha test on oC0.a: Xenos CompareFunction bits (1 less, 2 equal, 4 greater), 7 = always; compiled when
			// XE_ALPHA_TEST is non-zero (default 1)
			g.gl.flags |= GLSL_FLAG_ALPHA_TEST | GLSL_FLAG_DISCARD
			gl_default(g, "XE_ALPHA_TEST", "1")
			strings.write_string(&g.body, "#if XE_ALPHA_TEST\n")
			fn := gl_tmp(g, "uint", "xe_alpha_test.x")
			ref := gl_tmp(g, "float", "uintBitsToFloat(xe_alpha_test.y)")
			a := gl_tmp(g, "float", "oC0.w")
			lt := gl_tmp(g, "bool", fmt.tprintf("(%s < %s) && ((%s & 1u) != 0u)", a, ref, fn))
			eq := gl_tmp(g, "bool", fmt.tprintf("(%s == %s) && ((%s & 2u) != 0u)", a, ref, fn))
			gt := gl_tmp(g, "bool", fmt.tprintf("(%s > %s) && ((%s & 4u) != 0u)", a, ref, fn))
			pass := gl_tmp(g, "bool", fmt.tprintf("((%s || %s) || %s) || (%s == 7u)", lt, eq, gt, fn))
			gl_line(g, "if (!%s) discard;", pass)
			strings.write_string(&g.body, "#endif\n")
		}
		g.gl.color_outputs = g.meta.color_outputs
		for i in u32(0) ..< 4 {
			if g.meta.color_outputs & (1 << i) == 0 {continue}
			fmt.sbprintf(&g.iface, "layout(location = %d) out highp vec4 xe_color_%d;\n", i, i)
			gl_line(g, "xe_color_%d = oC%d * xe_color_exp_bias.%s;", i, i, XYZW_STR[i])
		}
		// clamped as the SPIR-V FragDepth
		if g.meta.depth_output {
			g.gl.flags |= GLSL_FLAG_DEPTH
			gl_line(g, "gl_FragDepth = xe_sat(oDepth.x);")
		}
		if g.meta.kills {g.gl.flags |= GLSL_FLAG_DISCARD}
	case .Compute:
	}
}

// ---- vertex fetch ----

// element k's raw word j source: the attribute (declared on first use) or the buffer (texture buffer in the vertex
// stages, storage buffer in compute), "" for element 31 (no element: zeros)
@(private)
gl_vertex_attribute :: proc(g: ^G, k: int) -> string {
	if g.gl.attributes & (1 << u32(k)) == 0 {
		g.gl.attributes |= 1 << u32(k)
		gl_default(g, fmt.tprintf("XE_ATTR_%d", k), fmt.tprintf("%d", k))
		fmt.sbprintf(&g.decls, "layout(location = XE_ATTR_%d) in highp uvec4 xe_attr_%d; // vertex element %d at the vertex index\n", k, k, k)
	}
	return fmt.tprintf("xe_attr_%d", k)
}

@(private)
gl_vertex_buffer :: proc(g: ^G, k: int) -> string {
	if name, ok := g.vbuf[k]; ok {return name}
	g.gl.buffer_elements |= 1 << u32(k)
	name: string
	if g.model == .Compute {
		b := g.ssbos
		g.ssbos += 1
		append(&g.gl.units, GLSL_Unit{kind = GLSL_UNIT_STORAGE_VERTEX_BUFFER, fetch = u8(k), unit = u8(b)})
		fmt.sbprintf(&g.decls, "layout(std430, binding = %d) readonly buffer XeVertexBuffer%d {{ uint xe_vb%d[]; }}; // vertex element %d's stream\n", b, k, k, k)
		name = fmt.aprintf("xe_vb%d", k, allocator = context.temp_allocator)
	} else {
		u := g.units
		g.units += 1
		append(&g.gl.units, GLSL_Unit{kind = GLSL_UNIT_VERTEX_BUFFER, fetch = u8(k), unit = u8(u)})
		fmt.sbprintf(&g.decls, "layout(binding = %s) uniform highp usamplerBuffer xe_vertex_buffer_%d; // vertex element %d's stream (R32UI)\n", gl_unit_binding(g, u), k, k)
		name = fmt.aprintf("xe_vertex_buffer_%d", k, allocator = context.temp_allocator)
	}
	g.vbuf[k] = name
	return name
}

// the binding of texture unit u: a literal in fragment / compute shaders, XE_VS_UNIT_u (default u) in vertex ones
@(private)
gl_unit_binding :: proc(g: ^G, u: int) -> string {
	if g.model == .Fragment || g.model == .Compute {return fmt.tprintf("%d", u)}
	name := fmt.tprintf("XE_VS_UNIT_%d", u)
	gl_default(g, name, fmt.tprintf("%d", u))
	return name
}

@(private)
gl_emit_vfetch :: proc(g: ^G, in_: ^Instr) {
	if !(g.stage == .Vertex && g.p.vfetch_count > 0) {return}
	f := &in_.vf
	full := &in_.vf_full
	// the vertex element the D3D runtime patches into this vfetch
	k := -1
	for v, i in g.c.vertex_elements {if v.address == in_.address {k = i}}
	if k < 0 {k = 31} // not in the patch list: element 31 (left unbound = zeros unless the device fills it)
	g.meta.vertex_elements = max(g.meta.vertex_elements, k + 1)
	// the attribute / buffer of the first element of the same usage and index: the device fills both from the same
	// declaration element (its stream, offset and format), so they share one (the water reads every element of its
	// three patch vertices)
	rep := k
	if k < len(g.c.vertex_elements) {
		e := g.c.vertex_elements[k]
		for v, i in g.c.vertex_elements {
			if v.usage == e.usage && v.index == e.index {rep = i; break}
		}
		gl_line(g, "// vfetch: vertex element %d (%v%d)", k, e.usage, e.index)
	}
	el := gl_tmp(g, "uvec4", fmt.tprintf("XE_VE_ELEMENT(%d)", k))
	stream := gl_tmp(g, "uint", fmt.tprintf("%s.x & 15u", el))
	st := gl_tmp(g, "uvec4", fmt.tprintf("xe_stream[%s]", stream))
	offset := gl_tmp(g, "uint", fmt.tprintf("%s.y", el))
	flags := gl_tmp(g, "uint", fmt.tprintf("%s.w", el))
	size := gl_tmp(g, "uint", fmt.tprintf("%s.z", st))
	sw := gl_tmp(g, "uint", fmt.tprintf("XE_VE_STREAM_W(%d, %s.w)", k, st))
	stride := gl_tmp(g, "uint", fmt.tprintf("%s & 0xFFFFu", sw))
	endian := gl_tmp(g, "uint", fmt.tprintf("(%s >> 16u) & 3u", sw))
	// index from the source register
	src := gl_tmp(g, "vec4", gl_reg(g, full.src_reg, full.src_rel))
	fi := gl_tmp(g, "float", hl_comp(src, full.src_swz))
	if full.index_rounded {fi = gl_tmp(g, "float", fmt.tprintf("%s + 0.5", fi))}
	idx := gl_tmp(g, "int", fmt.tprintf("int(floor(%s))", fi))
	byte_addr := gl_tmp(g, "int", fmt.tprintf("(%s * int(%s)) + int(%s)", idx, stride, offset))
	nonneg := gl_tmp(g, "bool", fmt.tprintf("%s >= 0", idx))
	ba := gl_tmp(g, "uint", fmt.tprintf("uint(%s)", byte_addr))
	// the element's four words: through its attribute when the index is the vertex index (the attribute holds the
	// words at that vertex), else from its stream (stream.x: the byte offset of vertex 0 in what the backend bound);
	// each word past the stream's size reads zero, as in the other backends
	attr := k < 31 && g.attr_fetch[g.instr]
	words: [4]string
	for j in u32(0) ..< 4 {
		end_ := gl_tmp(g, "uint", fmt.tprintf("%s + %du", ba, 4 * (j + 1)))
		ok := gl_tmp(g, "bool", fmt.tprintf("%s && (%s <= %s)", nonneg, end_, size))
		w: string
		switch {
		case k == 31:
			w = "0u"
		case attr:
			w = fmt.tprintf("%s.%s", gl_vertex_attribute(g, rep), XYZW_STR[j])
		case:
			wi := gl_tmp(g, "uint", fmt.tprintf("%s ? ((%s >> 2u) + %du) : 0u", ok, ba, j))
			buf := gl_vertex_buffer(g, rep)
			if g.model == .Compute {
				w = gl_tmp(g, "uint", fmt.tprintf("%s[(%s.x >> 2u) + %s]", buf, st, wi))
			} else {
				w = gl_tmp(g, "uint", fmt.tprintf("texelFetch(%s, int((%s.x >> 2u) + %s)).x", buf, st, wi))
			}
		}
		words[j] = gl_tmp(g, "uint", fmt.tprintf("%s ? %s : 0u", ok, w))
	}
	wv := gl_tmp(g, "uvec4", fmt.tprintf("uvec4(%s, %s, %s, %s)", words[0], words[1], words[2], words[3]))
	wv = gl_tmp(g, "uvec4", fmt.tprintf("xe_endian_swap(%s, %s)", wv, endian))
	gl_vfetch_decode_fn(g)
	val := gl_tmp(g, "vec4", fmt.tprintf("xe_vfetch_decode(%s, XE_VE_UNPACK(%d), XE_VE_DENOM(%d))", wv, k, k))
	val = gl_vfetch_declaration_swizzle(g, val, flags)
	gl_store_fetch_result(g, f.dst_reg, f.dst_rel, f.dst_swz, val)
}

// The declaration type's swizzle (as vfetch_declaration_swizzle)
@(private)
gl_vfetch_declaration_swizzle :: proc(g: ^G, val: string, flags: string) -> string {
	has := gl_tmp(g, "bool", fmt.tprintf("(%s & %s) != 0u", flags, hl_ulit(VF_HAS_SWIZZLE)))
	comps: [4]string
	for k in u32(0) ..< 4 {
		s := gl_tmp(g, "uint", fmt.tprintf("(%s >> %du) & 7u", flags, VF_SWIZZLE_SHIFT + 3 * k))
		// 0-3: that component, 5: one, 4 / 6 / 7: zero
		picked := gl_tmp(g, "float", fmt.tprintf("%s[%s & 3u]", val, s))
		constant := gl_tmp(g, "float", fmt.tprintf("(%s == 5u) ? 1.0 : 0.0", s))
		c := gl_tmp(g, "float", fmt.tprintf("(%s < 4u) ? %s : %s", s, picked, constant))
		comps[k] = gl_tmp(g, "float", fmt.tprintf("%s ? %s : %s", has, c, hl_comp(val, k)))
	}
	return gl_tmp(g, "vec4", fmt.tprintf("vec4(%s, %s, %s, %s)", comps[0], comps[1], comps[2], comps[3]))
}

// vec4 xe_vfetch_decode(uvec4 words, uvec4 unpack, vec4 denominator): as vfetch_decode_fn
@(private)
gl_vfetch_decode_fn :: proc(g: ^G) {
	if g.fn_vdecode {return}
	g.fn_vdecode = true
	s := &g.fns
	strings.write_string(s, "vec4 xe_vfetch_decode(uvec4 wv, uvec4 un, vec4 den) {\n")
	strings.write_string(s, "\tuint lay = un.x;\n\tuint widths = un.y;\n\tuint mode_flags = un.z;\n\tuvec4 raw;\n\tivec4 sx;\n\tuvec4 width;\n")
	for c in u32(0) ..< 4 {
		fmt.sbprintf(s, "\t{{\n\t\tuint at = (lay >> %du) & 0xFFu;\n\t\tuint bit = at & 31u;\n\t\tuint word = wv[(at >> 5u) & 3u];\n", 8 * c)
		fmt.sbprintf(s, "\t\twidth.%s = (widths >> %du) & 0xFFu;\n", XYZW_STR[c], 8 * c)
		fmt.sbprintf(s, "\t\traw.%s = xe_ubfe(word, bit, width.%s);\n", XYZW_STR[c], XYZW_STR[c])
		fmt.sbprintf(s, "\t\tsx.%s = xe_sbfe(word, bit, width.%s);\n\t}}\n", XYZW_STR[c], XYZW_STR[c])
	}
	fmt.sbprintf(s, "\tbool is_signed = (mode_flags & %s) != 0u;\n", hl_ulit(VF_SIGNED))
	fmt.sbprintf(s, "\tbool integer = (mode_flags & %s) != 0u;\n", hl_ulit(VF_INTEGER))
	fmt.sbprintf(s, "\tbool no_zero = (mode_flags & %s) != 0u;\n", hl_ulit(VF_NO_ZERO))
	fmt.sbprintf(s, "\tuint mode = (mode_flags >> %du) & 3u;\n", u32(VF_MODE_SHIFT))
	// fixed point
	strings.write_string(s, "\tvec4 x = is_signed ? vec4(sx) : vec4(raw);\n")
	strings.write_string(s, "\tvec4 xn = no_zero ? ((x * 2.0) + 1.0) : x;\n")
	strings.write_string(s, "\tvec4 q = xn / den;\n")
	strings.write_string(s, "\tbool clamped = is_signed && !no_zero;\n")
	strings.write_string(s, "\tq = clamped ? max(q, vec4(-1.0)) : q;\n")
	strings.write_string(s, "\tvec4 fixed_point = integer ? x : q;\n")
	strings.write_string(s, "\tfixed_point = mix(vec4(0.0), fixed_point, notEqual(width, uvec4(0u)));\n")
	// floats
	strings.write_string(s, "\tvec4 halves = vec4(unpackHalf2x16(raw.x).x, unpackHalf2x16(raw.y).x, unpackHalf2x16(raw.z).x, unpackHalf2x16(raw.w).x);\n")
	fmt.sbprintf(s, "\tvec4 val = (mode == %du) ? halves : ((mode == %du) ? uintBitsToFloat(raw) : fixed_point);\n", u32(VF_MODE_HALF), u32(VF_MODE_FLOAT))
	strings.write_string(s, "\treturn val * uintBitsToFloat(un.w);\n}\n\n")
}

// ---- texture fetch ----

// the combined sampler of (fetch constant, image kind, sampler variant) at the module's next texture unit
@(private)
gl_sampler_var :: proc(g: ^G, fetch: u32, kind: u32, variant: u32) -> string {
	key := fetch | kind << 8 | variant << 16
	if name, ok := g.tex[key]; ok {return name}
	dn := [4]string{"2d", "3d", "cube", "stacked"}
	types := [4]string{"sampler2D", "sampler3D", "samplerCube", "sampler2DArray"}
	name := fmt.aprintf("xe_tf%d_%s_s%d", fetch, dn[kind], variant, allocator = context.temp_allocator)
	u := g.units
	g.units += 1
	append(&g.gl.units, GLSL_Unit{kind = u8(kind), fetch = u8(fetch), variant = u8(variant), unit = u8(u)})
	// a tfetch3D's two kinds: XE_TF<n>_3D / XE_TF<n>_STACKED keeps one (gl_emit_tfetch)
	guard := kind == TEX_3D ? "STACKED" : (kind == TEX_STACKED ? "3D" : "")
	if guard != "" {fmt.sbprintf(&g.decls, "#ifndef XE_TF%d_%s\n", fetch, guard)}
	fmt.sbprintf(&g.decls, "layout(binding = %s) uniform highp %s %s;\n", gl_unit_binding(g, u), types[kind], name)
	if guard != "" {strings.write_string(&g.decls, "#endif\n")}
	g.tex[key] = name
	return name
}

// a dword of the fetch constants (XeFetch.f, dword dw)
@(private)
gl_fetch_dword :: proc(g: ^G, dw: u32) -> string {return gl_tmp(g, "uint", fmt.tprintf("xe_f[%d].%s", dw >> 2, XYZW_STR[dw & 3]))}

@(private)
gl_sample :: proc(g: ^G, f: ^Texture_Fetch, kind: u32, coord: string) -> string {
	fc := f.const_index
	variant := sampler_variant(f)
	found := false
	for u in g.meta.textures {if u.fetch == fc && u.dim == kind && u.sampler == variant {found = true}}
	if !found {append(&g.meta.textures, Texture_Use{fetch = fc, dim = kind, sampler = variant})}
	sv := gl_sampler_var(g, fc, kind, variant)
	frag := g.model == .Fragment
	// LOD: instruction LODBias (+ register LOD). The fetch constant's LOD bias (dword 4 bits 12-21, signed, 1/32), which
	// the other backends leave to the host sampler (Vulkan's mipLodBias, added to implicit and explicit LODs alike), is
	// added here: GLES samplers have no LOD bias. Gradients scale by 2^bias instead.
	bias := f32(f.lod_bias) / 16
	lod := gl_flit(bias)
	if f.use_reg_lod {lod = gl_tmp(g, "float", fmt.tprintf("xe_lod + %s", lod))}
	dw4 := fc * 6 + 4
	fcb := gl_tmp(g, "float", fmt.tprintf("float(bitfieldExtract(int(xe_f[%d].%s), 12, 10)) * 0.03125", dw4 >> 2, XYZW_STR[dw4 & 3]))
	if f.use_comp_lod && f.use_reg_gradients {
		// register gradients (setGradientH/V), scaled by 2^(bias + register LOD) as Xenia does
		gn := kind == TEX_2D || kind == TEX_STACKED ? 2 : 3
		scale := gl_tmp(g, "float", fmt.tprintf("exp2(%s + %s)", lod, fcb))
		gh := gl_tmp(g, "vec3", fmt.tprintf("xe_grad_h * %s", scale))
		gv := gl_tmp(g, "vec3", fmt.tprintf("xe_grad_v * %s", scale))
		if gn == 2 {
			gh = fmt.tprintf("%s.xy", gh)
			gv = fmt.tprintf("%s.xy", gv)
		}
		return gl_tmp(g, "vec4", fmt.tprintf("textureGrad(%s, %s, %s, %s)", sv, coord, gh, gv))
	}
	if frag && f.use_comp_lod {
		if kind == TEX_2D && g.mask_pixel_position != "" && g.p.guest_grid.sampler_mask & (1 << fc) != 0 {
			// Same four guest-centre samples and gradients as sample_guest_grid in io.odin.
			phase := gl_tmp(g, "vec2", fmt.tprintf("fract(%s)", g.mask_pixel_position))
			dx := gl_tmp(g, "vec2", fmt.tprintf("dFdx(%s) / %s", coord, g.mask_pixel_scale))
			dy := gl_tmp(g, "vec2", fmt.tprintf("dFdy(%s) / %s", coord, g.mask_pixel_scale))
			corner := gl_tmp(g, "vec2", fmt.tprintf("%s - %s.x * %s - %s.y * %s", coord, phase, dx, phase, dy))
			gx := gl_tmp(g, "vec2", fmt.tprintf("%s * exp2(%s + %s)", dx, lod, fcb))
			gy := gl_tmp(g, "vec2", fmt.tprintf("%s * exp2(%s + %s)", dy, lod, fcb))
			samples: [4]string
			points := [4]string{corner, fmt.tprintf("%s + %s", corner, dx), fmt.tprintf("%s + %s", corner, dy),
			                    fmt.tprintf("%s + %s + %s", corner, dx, dy)}
			for point, i in points {
				samples[i] = gl_tmp(g, "vec4", fmt.tprintf("textureGrad(%s, %s, %s, %s)", sv, point, gx, gy))
			}
			return gl_tmp(g, "vec4", fmt.tprintf("mix(mix(%s, %s, %s.x), mix(%s, %s, %s.x), %s.y)",
				samples[0], samples[1], phase, samples[2], samples[3], phase, phase))
		}
		if f.use_reg_lod || bias != 0 {return gl_tmp(g, "vec4", fmt.tprintf("texture(%s, %s, %s + %s)", sv, coord, lod, fcb))}
		return gl_tmp(g, "vec4", fmt.tprintf("texture(%s, %s, %s)", sv, coord, fcb))
	}
	if frag && kind == TEX_CUBE {
		// Halo 3 PC MCC (environment_mapping.fx): bias explicit-LOD cubemap fetches by screen-space
		// derivative of the normalized direction to eliminate 1px bevel/silhouette rim aliasing.
		dir := gl_tmp(g, "vec3", fmt.tprintf("normalize(%s)", coord))
		gx := gl_tmp(g, "float", fmt.tprintf("length(dFdx(%s))", dir))
		gy := gl_tmp(g, "float", fmt.tprintf("length(dFdy(%s))", dir))
		base_lod := gl_tmp(g, "float", fmt.tprintf("(6.0 * sqrt(max(%s, %s))) - 0.6", gx, gy))
		lod = gl_tmp(g, "float", fmt.tprintf("max(%s, %s)", lod, base_lod))
	}
	return gl_tmp(g, "vec4", fmt.tprintf("textureLod(%s, %s, %s + %s)", sv, coord, lod, fcb))
}

// A tfetch3D of stacked 2D layers (as sample_stacked)
@(private)
gl_sample_stacked :: proc(g: ^G, f: ^Texture_Fetch, c: [3]string, depth: string) -> string {
	fc := f.const_index
	vol_linear :: proc(g: ^G, fc: u32, filter: u32, bit: u32) -> (string, bool) {
		switch filter {
		case 1: return "true", false
		case 3:
			d4 := gl_fetch_dword(g, fc * 6 + 4)
			return gl_tmp(g, "bool", fmt.tprintf("(%s & %s) != 0u", d4, hl_ulit(1 << bit))), false
		}
		return "false", true
	}
	gradients := g.model == .Fragment && f.use_comp_lod
	mag, mag_point := vol_linear(g, fc, f.vol_mag_filter, 0)
	linear := mag
	static_point := mag_point
	if gradients && (f.vol_min_filter != f.vol_mag_filter || f.vol_mag_filter == 3) { // the filters may differ
		min_, min_point := vol_linear(g, fc, f.vol_min_filter, 1)
		// layers per pixel: the larger screen-space change of the layer coordinate
		gz_h, gz_v: string
		if f.use_reg_gradients {
			gz_h = gl_tmp(g, "float", "xe_grad_h.z")
			gz_v = gl_tmp(g, "float", "xe_grad_v.z")
		} else {
			gz_h = gl_tmp(g, "float", fmt.tprintf("dFdx(%s)", c[2]))
			gz_v = gl_tmp(g, "float", fmt.tprintf("dFdy(%s)", c[2]))
		}
		gm := gl_tmp(g, "float", fmt.tprintf("max(abs(%s), abs(%s))", gz_h, gz_v))
		if f.use_reg_gradients && f.unnormalized {gm = gl_tmp(g, "float", fmt.tprintf("%s / %s", gm, depth))}
		minifying := gl_tmp(g, "bool", fmt.tprintf("(%s * %s) > 1.0", gm, depth)) // NaN magnifies
		linear = gl_tmp(g, "bool", fmt.tprintf("%s ? %s : %s", minifying, min_, mag))
		static_point = mag_point && min_point
	}
	z := gl_tmp(g, "float", fmt.tprintf("%s * %s", c[2], depth))
	if !static_point {z = gl_tmp(g, "float", fmt.tprintf("%s ? (%s - 0.5) : %s", linear, z, z))}
	l0 := gl_tmp(g, "float", fmt.tprintf("floor(%s)", z))
	d0 := gl_fetch_dword(g, fc * 6 + 0)
	wrap := gl_tmp(g, "bool", fmt.tprintf("((%s >> 16u) & 7u) == 0u", d0))
	layer :: proc(g: ^G, l, depth, wrap: string) -> string {
		// wrap: l mod depth (floored); otherwise as is, the sampler clamping it to 0 .. depth - 1
		m := gl_tmp(g, "float", fmt.tprintf("%s - (%s * floor(%s / %s))", l, depth, l, depth))
		return gl_tmp(g, "float", fmt.tprintf("%s ? %s : %s", wrap, m, l))
	}
	s0 := gl_sample(g, f, TEX_STACKED, fmt.tprintf("vec3(%s, %s, %s)", c[0], c[1], layer(g, l0, depth, wrap)))
	if static_point {return s0}
	l1 := gl_tmp(g, "float", fmt.tprintf("%s + 1.0", l0))
	s1 := gl_sample(g, f, TEX_STACKED, fmt.tprintf("vec3(%s, %s, %s)", c[0], c[1], layer(g, l1, depth, wrap)))
	frac_ := gl_tmp(g, "float", fmt.tprintf("%s ? (%s - %s) : 0.0", linear, z, l0))
	return gl_tmp(g, "vec4", fmt.tprintf("%s + ((%s - %s) * %s)", s0, s1, s0, frac_))
}

@(private)
gl_emit_tfetch :: proc(g: ^G, in_: ^Instr) {
	f := &in_.tf
	src := gl_tmp(g, "vec4", gl_reg(g, f.src_reg, f.src_rel))
	cx := gl_tmp(g, "float", hl_comp(src, f.src_swz & 3))
	cy := gl_tmp(g, "float", hl_comp(src, (f.src_swz >> 2) & 3))
	cz := gl_tmp(g, "float", hl_comp(src, (f.src_swz >> 4) & 3))
	frag := g.model == .Fragment
	zero4 := gl_splat(4, 0)
	#partial switch f.op {
	case .Set_Tex_Lod:
		gl_line(g, "xe_lod = %s;", cx)
		return
	case .Set_Grad_H, .Set_Grad_V:
		gl_line(g, "%s = vec3(%s, %s, %s);", f.op == .Set_Grad_H ? "xe_grad_h" : "xe_grad_v", cx, cy, cz)
		return
	case .Get_Gradients:
		r := zero4
		if frag {r = gl_tmp(g, "vec4", fmt.tprintf("vec4(dFdx(%s), dFdy(%s), dFdx(%s), dFdy(%s))", cx, cx, cy, cy))}
		gl_store_fetch_result(g, f.dst_reg, f.dst_rel, f.dst_swz, r)
		return
	case .Get_Border_Frac, .Get_Comp_Tex_Lod:
		gl_store_fetch_result(g, f.dst_reg, f.dst_rel, f.dst_swz, zero4)
		return
	case .Texture_Fetch, .Get_Weights:
	case:
		gl_store_fetch_result(g, f.dst_reg, f.dst_rel, f.dst_swz, zero4)
		return
	}
	dim: u32 = 0
	switch f.dimension {
	case 2: dim = 1
	case 3: dim = 2
	}
	fc := f.const_index
	coords := [3]string{cx, cy, cz}
	r: string
	switch dim {
	case 2:
		if f.op == .Get_Weights {
			gl_store_fetch_result(g, f.dst_reg, f.dst_rel, f.dst_swz, zero4) // cube lerp factors: unused by Halo 3
			return
		}
		// cube: SC / TC in 1..2 and the face index (cube ALU instruction output) back to a direction (Xenia)
		sc := gl_tmp(g, "float", fmt.tprintf("(%s * 2.0) - 3.0", cx))
		tc := gl_tmp(g, "float", fmt.tprintf("(%s * 2.0) - 3.0", cy))
		face := gl_tmp(g, "uint", fmt.tprintf("uint(clamp(floor(%s), 0.0, 5.0))", cz))
		axis := gl_tmp(g, "uint", fmt.tprintf("%s >> 1u", face))
		neg := gl_tmp(g, "bool", fmt.tprintf("(%s & 1u) != 0u", face))
		sign := gl_tmp(g, "float", fmt.tprintf("%s ? -1.0 : 1.0", neg))
		nsc := gl_tmp(g, "float", fmt.tprintf("-%s", sc))
		ntc := gl_tmp(g, "float", fmt.tprintf("-%s", tc))
		is_x := gl_tmp(g, "bool", fmt.tprintf("%s == 0u", axis))
		is_y := gl_tmp(g, "bool", fmt.tprintf("%s == 1u", axis))
		sel :: proc(g: ^G, c, x, y: string) -> string {return gl_tmp(g, "float", fmt.tprintf("%s ? %s : %s", c, x, y))}
		// x major: (sign, -tc, neg ? sc : -sc); y major: (sc, sign, neg ? -tc : tc); z major: (neg ? -sc : sc, -tc, sign)
		x := sel(g, is_x, sign, sel(g, is_y, sc, sel(g, neg, nsc, sc)))
		y := sel(g, is_x, ntc, sel(g, is_y, sign, ntc))
		zz := sel(g, is_x, sel(g, neg, sc, nsc), sel(g, is_y, sel(g, neg, ntc, tc), sign))
		r = gl_sample(g, f, TEX_CUBE, fmt.tprintf("vec3(%s, %s, %s)", x, y, zz))
	case 0:
		sizes := gl_fetch_sizes(g, fc, TEX_2D)
		if f.op == .Get_Weights {
			gl_store_fetch_result(g, f.dst_reg, f.dst_rel, f.dst_swz, gl_weights(g, f, coords, sizes, 2))
			return
		}
		if g.mask_pixel_position != "" && g.p.guest_grid.sampler_mask & (1 << fc) != 0 {
			xform := gl_operand_raw(g, &Operand{reg = g.p.guest_grid.xform})
			uv := gl_tmp(g, "vec2", fmt.tprintf("%s * %s.xy + %s.zw", g.mask_pixel_position, xform, xform))
			uv = gl_tmp(g, "vec2", fmt.tprintf("xe_ndc_scale.w < 1.0 ? %s : vec2(%s, %s)", uv, cx, cy))
			coords[0], coords[1] = hl_comp(uv, 0), hl_comp(uv, 1)
		}
		c := gl_fetch_coords_2d(g, f, coords, fc)
		r = gl_sample(g, f, TEX_2D, fmt.tprintf("vec2(%s, %s)", c[0], c[1]))
	case 1:
		// tfetch3D: a real 3D texture or stacked 2D layers, by the fetch constant's data dimension (dword 5 bits
		// 9-10: 2 = 3D); both are bound, the branch is dynamically uniform. XE_TF<n>_3D / XE_TF<n>_STACKED (the kind
		// of the texture the draw binds) keep one of them, and its unit: a module with more than 16 units needs that
		g.gl.flags |= GLSL_FLAG_TFETCH3D
		d5 := gl_fetch_dword(g, fc * 6 + 5)
		is3d := gl_tmp(g, "bool", fmt.tprintf("((%s >> 9u) & 3u) == 2u", d5))
		fmt.sbprintf(&g.body, "#if defined(XE_TF%d_3D)\n", fc)
		gl_line(g, "%s = true;", is3d)
		fmt.sbprintf(&g.body, "#elif defined(XE_TF%d_STACKED)\n", fc)
		gl_line(g, "%s = false;", is3d)
		strings.write_string(&g.body, "#endif\n")
		res := gl_tmp(g, "vec4", "vec4(0.0)")
		fmt.sbprintf(&g.body, "#ifndef XE_TF%d_STACKED\n", fc)
		gl_open(g, "if (%s) {{", is3d)
		{
			s3 := gl_fetch_sizes(g, fc, TEX_3D)
			if f.op == .Get_Weights {
				gl_line(g, "%s = %s;", res, gl_weights(g, f, coords, s3, 3))
			} else {
				c := gl_fetch_coords(g, f, coords, s3, 3)
				gl_line(g, "%s = %s;", res, gl_sample(g, f, TEX_3D, fmt.tprintf("vec3(%s, %s, %s)", c[0], c[1], c[2])))
			}
		}
		gl_close(g)
		fmt.sbprintf(&g.body, "#endif\n#ifndef XE_TF%d_3D\n", fc)
		gl_open(g, "if (!%s) {{", is3d)
		{
			ss := gl_fetch_sizes(g, fc, TEX_STACKED)
			if f.op == .Get_Weights {
				gl_line(g, "%s = %s;", res, gl_weights(g, f, coords, ss, 3))
			} else {
				gl_line(g, "%s = %s;", res, gl_sample_stacked(g, f, gl_fetch_coords(g, f, coords, ss, 3), ss[2]))
			}
		}
		gl_close(g)
		strings.write_string(&g.body, "#endif\n")
		r = gl_tmp(g, "vec4", res)
		if f.op == .Get_Weights {
			gl_store_fetch_result(g, f.dst_reg, f.dst_rel, f.dst_swz, r)
			return
		}
	}
	// GPUSIGN_GAMMA: degammaed here, after the swizzle, as Xenia does (the host image holds the raw codes)
	r = gl_fetch_gamma(g, fc, r)
	// the fetch constant's exp_adjust as the scale 2^exp_adjust (XeFetch.derived[n].y)
	r = gl_tmp(g, "vec4", fmt.tprintf("%s * uintBitsToFloat(xe_fetch_derived[%d].y)", r, fc))
	gl_store_fetch_result(g, f.dst_reg, f.dst_rel, f.dst_swz, r)
}

// vec4 xe_pwl_gamma_to_linear(vec4 gamma): as pwl_gamma_to_linear
@(private)
gl_pwl_gamma_fn :: proc(g: ^G) {
	if g.fn_gamma {return}
	g.fn_gamma = true
	s := &g.fns
	strings.write_string(s, "vec4 xe_pwl_gamma_to_linear(vec4 gamma) {\n")
	strings.write_string(s, "\tvec4 g = xe_sat(gamma); // NaN to 0\n")
	fmt.sbprintf(s, "\tbvec4 ge3 = greaterThanEqual(g, vec4(%s));\n", gl_flit(192.0 / 255.0))
	fmt.sbprintf(s, "\tvec4 scale32 = mix(vec4(%s), vec4(%s), ge3);\n", gl_flit(4.0 / 1024.0), gl_flit(8.0 / 1024.0))
	fmt.sbprintf(s, "\tvec4 offset32 = mix(vec4(%s), vec4(%s), ge3);\n", gl_flit(-256), gl_flit(-1024))
	fmt.sbprintf(s, "\tbvec4 ge1 = greaterThanEqual(g, vec4(%s));\n", gl_flit(64.0 / 255.0))
	fmt.sbprintf(s, "\tvec4 scale10 = mix(vec4(%s), vec4(%s), ge1);\n", gl_flit(1.0 / 1024.0), gl_flit(2.0 / 1024.0))
	fmt.sbprintf(s, "\tvec4 offset10 = mix(vec4(%s), vec4(%s), ge1);\n", gl_flit(0), gl_flit(-64))
	fmt.sbprintf(s, "\tbvec4 ge2 = greaterThanEqual(g, vec4(%s));\n", gl_flit(96.0 / 255.0))
	strings.write_string(s, "\tvec4 scale = mix(scale10, scale32, ge2);\n")
	strings.write_string(s, "\tvec4 offset = mix(offset10, offset32, ge2);\n")
	// linear = gamma * (255 * 1024) * scale + offset; linear += trunc(linear * scale); linear /= 1023
	fmt.sbprintf(s, "\tvec4 lin = ((g * %s) * scale) + offset;\n", gl_flit(255.0 * 1024.0))
	strings.write_string(s, "\tlin = lin + trunc(lin * scale);\n")
	fmt.sbprintf(s, "\treturn lin * %s;\n}}\n\n", gl_flit(1.0 / 1023.0))
}

// GPUSIGN_GAMMA per result component (as fetch_gamma), under a branch on the mask: it is the draw's (dynamically
// uniform), and most fetches have none, so the piecewise-linear curve is not paid for every fetch
@(private)
gl_fetch_gamma :: proc(g: ^G, fc: u32, r: string) -> string {
	gl_pwl_gamma_fn(g)
	m := gl_tmp(g, "uint", fmt.tprintf("xe_fetch_derived[%d].x", fc))
	res := gl_tmp(g, "vec4", r)
	gl_open(g, "if (%s != 0u) {{", m)
	mask := gl_tmp(g, "bvec4", fmt.tprintf("notEqual(uvec4(%s) & uvec4(1u, 2u, 4u, 8u), uvec4(0u))", m))
	gl_line(g, "%s = mix(%s, xe_pwl_gamma_to_linear(%s), %s);", res, r, r, mask)
	gl_close(g)
	return res
}

// getWeights: bilinear lerp factors fract(coord * size + offset - 0.5) (as weights)
@(private)
gl_weights :: proc(g: ^G, f: ^Texture_Fetch, c: [3]string, sizes: [3]string, n: int) -> string {
	offs := [3]i32{f.offset_x, f.offset_y, f.offset_z}
	w := [3]string{"0.0", "0.0", "0.0"}
	for k in 0 ..< n {
		texel := f.unnormalized ? c[k] : gl_tmp(g, "float", fmt.tprintf("%s * %s", c[k], sizes[k]))
		w[k] = gl_tmp(g, "float", fmt.tprintf("fract(%s + %s)", texel, gl_flit(f32(offs[k]) * 0.5 + TEXEL_EPSILON - 0.5)))
	}
	return gl_tmp(g, "vec4", fmt.tprintf("vec4(%s, %s, %s, 0.0)", w[0], w[1], w[2]))
}

// guest texture size (texels) for an image kind from fetch constant dword 2 (as fetch_sizes)
@(private)
gl_fetch_sizes :: proc(g: ^G, fc: u32, kind: u32) -> (s: [3]string) {
	d2 := gl_fetch_dword(g, fc * 6 + 2)
	ux1 :: proc(g: ^G, w: string, off, n: u32) -> string {
		return gl_tmp(g, "float", fmt.tprintf("float(((%s >> %du) & 0x%Xu) + 1u)", w, off, (u32(1) << n) - 1))
	}
	switch kind {
	case TEX_3D: s = {ux1(g, d2, 0, 11), ux1(g, d2, 11, 11), ux1(g, d2, 22, 10)}
	case TEX_STACKED: s = {ux1(g, d2, 0, 13), ux1(g, d2, 13, 13), ux1(g, d2, 26, 6)}
	case: s = {ux1(g, d2, 0, 13), ux1(g, d2, 13, 13), "1.0"}
	}
	return
}

// a fetch's texel offset along axis k plus the subtexel epsilon (as fetch_coords: a point-sampled unnormalized 2D
// fetch takes one 8-bit subtexel step, so a fetch at integer VPOS keeps the texel starting there at 3840 wide)
@(private)
gl_fetch_offset :: proc(f: ^Texture_Fetch, k: int) -> f32 {
	offs := [3]i32{f.offset_x, f.offset_y, f.offset_z}
	epsilon := TEXEL_EPSILON
	if f.dimension == 1 && f.unnormalized && f.mag_filter == 0 && f.min_filter == 0 {epsilon = 1.0 / 256}
	return f32(offs[k]) * 0.5 + epsilon
}

// normalized coordinates of a 3D / stacked fetch (as fetch_coords; 2D fetches: gl_fetch_coords_2d)
@(private)
gl_fetch_coords :: proc(g: ^G, f: ^Texture_Fetch, c: [3]string, sizes: [3]string, n: int) -> (out: [3]string) {
	out = c
	for k in 0 ..< n {
		if f.unnormalized {out[k] = gl_tmp(g, "float", fmt.tprintf("%s / %s", out[k], sizes[k]))}
		d := gl_tmp(g, "float", fmt.tprintf("%s / %s", gl_flit(gl_fetch_offset(f, k)), sizes[k]))
		out[k] = gl_tmp(g, "float", fmt.tprintf("%s + %s", out[k], d))
	}
	return
}

// gl_fetch_coords for a 2D fetch, with the reciprocals of the guest width and height the device derives from the fetch
// constant (xe_fetch_derive: derived[n].z, .w as float bits): multiplies instead of the size decode and two divisions
@(private)
gl_fetch_coords_2d :: proc(g: ^G, f: ^Texture_Fetch, c: [3]string, fc: u32) -> (out: [3]string) {
	out = c
	rcp := [2]string{
		gl_tmp(g, "float", fmt.tprintf("uintBitsToFloat(xe_fetch_derived[%d].z)", fc)),
		gl_tmp(g, "float", fmt.tprintf("uintBitsToFloat(xe_fetch_derived[%d].w)", fc)),
	}
	for k in 0 ..< 2 {
		d := gl_flit(gl_fetch_offset(f, k))
		if f.unnormalized {
			out[k] = gl_tmp(g, "float", fmt.tprintf("(%s + %s) * %s", out[k], d, rcp[k]))
		} else {
			out[k] = gl_tmp(g, "float", fmt.tprintf("%s * %s + %s", d, rcp[k], out[k]))
		}
	}
	return
}

// ---- memory export ----

// at `alloc export` and at the end: store every eM# written since the previous flush (as memexport_flush)
@(private)
gl_memexport_flush :: proc(g: ^G) {
	gl_memexport_store_fn(g)
	mask := gl_tmp(g, "uint", "xe_em_mask")
	gl_open(g, "if (%s != 0u) {{", mask)
	ea := gl_tmp(g, "uvec4", "floatBitsToUint(eA)")
	for k in u32(0) ..< 5 {
		if g.p.exports & (1 << u64(EXPORT_DATA0 + k)) == 0 {continue} // eM# the program never writes
		gl_line(g, "if ((%s & %s) != 0u) xe_memexport_store(%s, eM%d, %du);", mask, hl_ulit(1 << k), ea, k, k)
	}
	gl_line(g, "xe_em_mask = 0u;")
	gl_close(g)
}

// void xe_memexport_store(uvec4 eA, vec4 value, uint element): as memexport_store_fn, writing the storage buffer of
// the matched XeSystem.memexport entry (entry e -> binding e, at byte offset entry.z + dwords * 4)
@(private)
gl_memexport_store_fn :: proc(g: ^G) {
	if g.fn_mstore {return}
	g.fn_mstore = true
	s := &g.fns
	strings.write_string(s, "void xe_memexport_write(uint entry, uint word, uint value) {\n")
	strings.write_string(s, "\tif (entry == 0u) xe_memexport[0].words[word] = value;\n")
	strings.write_string(s, "\telse if (entry == 1u) xe_memexport[1].words[word] = value;\n")
	strings.write_string(s, "\telse if (entry == 2u) xe_memexport[2].words[word] = value;\n")
	strings.write_string(s, "\telse xe_memexport[3].words[word] = value;\n}\n\n")
	strings.write_string(s, "void xe_memexport_store(uvec4 ea, vec4 v, uint k) {\n")
	strings.write_string(s, "\tuint base = ea.x & 0x3FFFFFFFu;\n\tuint index = ea.y & 0x7FFFFFu;\n\tuint fw = ea.z;\n\tuint count = ea.w & 0x7FFFFFu;\n")
	// the stream constant's fixed bits
	strings.write_string(s, "\tbool valid = all(equal(ea >> uvec4(30u, 23u, 20u, 23u), uvec4(1u, 0x96u, 0x4B0u, 0x96u)));\n")
	// the table entry whose range holds the stream's base (the first)
	strings.write_string(s, "\tbool found = false;\n\tuint size = 0u;\n\tuint skip = 0u;\n\tuint alo = 0u;\n\tuint entry = 0u;\n")
	for e in 0 ..< 4 {
		fmt.sbprintf(s, "\t{{\n\t\tuvec4 me = xe_memexport_ranges[%d];\n\t\tuint d = base - me.x;\n\t\tbool m = (d < me.y) && !found;\n", e)
		fmt.sbprintf(s, "\t\tsize = m ? me.y : size;\n\t\tskip = m ? d : skip;\n\t\talo = m ? me.z : alo;\n\t\tentry = m ? %du : entry;\n\t\tfound = found || m;\n\t}}\n", e)
	}
	strings.write_string(s, "\tuint format = (fw >> 8u) & 0x3Fu;\n")
	// SurfaceNumberFormat: bit 16 signed, bit 17 integer (0 unorm, 1 snorm, 2 uint, 3 sint; float formats ignore it)
	strings.write_string(s, "\tuint numfmt = (fw >> 16u) & 3u;\n\tbool swap_rb = (fw & 0x80000u) != 0u;\n\tuint endian = fw & 7u;\n")
	strings.write_string(s, "\tbool is4 = format == 38u;\n\tbool is2 = ((format == 37u) || (format == 32u)) || (format == 26u);\n")
	strings.write_string(s, "\tuint elem = is4 ? 4u : (is2 ? 2u : 1u);\n\tuint ik = index + k;\n\tuint off = skip + (ik * elem);\n")
	strings.write_string(s, "\tbool in_count = ik < count;\n\tbool in_size = (off + elem) <= size;\n")
	strings.write_string(s, "\tbool go = (valid && found) && (in_count && in_size);\n")
	// formats this export packs; any other writes nothing
	strings.write_string(s, "\tbool known = false;\n")
	for kf in ([]u32{6, 7, 25, 26, 31, 32, 36, 37, 38}) {fmt.sbprintf(s, "\tknown = known || (format == %du);\n", kf)}
	strings.write_string(s, "\tgo = go && known;\n\tif (go) {\n")
	strings.write_string(s, "\t\tvec4 vv = swap_rb ? v.zyxw : v;\n\t\tuvec4 bits = floatBitsToUint(vv);\n")
	strings.write_string(s, "\t\tuint h01 = packHalf2x16(vv.xy);\n\t\tuint h23 = packHalf2x16(vv.zw);\n")
	gl_pack_fixed(s, "p8888", "vv", {8, 8, 8, 8})
	gl_pack_fixed(s, "p2101010", "vv", {10, 10, 10, 2})
	gl_pack_fixed(s, "p1616", "vv", {16, 16, 0, 0})
	gl_pack_fixed(s, "p1616b", "vv.zwxy", {16, 16, 0, 0})
	strings.write_string(s, "\t\tuint w0 = bits.x;\n")
	strings.write_string(s, "\t\tw0 = (format == 6u) ? p8888 : w0;\n\t\tw0 = (format == 7u) ? p2101010 : w0;\n")
	strings.write_string(s, "\t\tw0 = (format == 25u) ? p1616 : w0;\n\t\tw0 = (format == 26u) ? p1616 : w0;\n")
	strings.write_string(s, "\t\tw0 = (format == 31u) ? h01 : w0;\n\t\tw0 = (format == 32u) ? h01 : w0;\n")
	strings.write_string(s, "\t\tuint w1 = (format == 26u) ? p1616b : bits.y;\n\t\tw1 = (format == 32u) ? h23 : w1;\n")
	strings.write_string(s, "\t\tuvec4 words = uvec4(w0, w1, bits.z, bits.w);\n")
	// Endian128: 0-3 per dword, 4 8in64 (dword pairs swapped), 5 8in128 (dwords reversed)
	strings.write_string(s, "\t\tuint e32 = (endian >= 4u) ? 2u : endian;\n\t\twords = xe_endian_swap(words, e32);\n")
	strings.write_string(s, "\t\tuvec4 pair = words.yxwz;\n\t\tuvec4 rev = words.wzyx;\n")
	strings.write_string(s, "\t\twords = (endian == 4u) ? pair : words;\n\t\twords = (endian == 5u) ? rev : words;\n")
	strings.write_string(s, "\t\tuint at = (alo >> 2u) + off;\n")
	strings.write_string(s, "\t\txe_memexport_write(entry, at, words.x);\n")
	for j in u32(1) ..< 4 {
		fmt.sbprintf(s, "\t\tif (%du < elem) xe_memexport_write(entry, at + %du, words.%s);\n", j, j, XYZW_STR[j])
	}
	strings.write_string(s, "\t}\n}\n\n")
}

// one dword from up to four fixed-point components (Direct3D conversion rules), as pack_fixed
@(private)
gl_pack_fixed :: proc(s: ^strings.Builder, name: string, v: string, widths: [4]u32) {
	fmt.sbprintf(s, "\t\tuint %s = 0u;\n", name)
	shift: u32 = 0
	for k in u32(0) ..< 4 {
		wd := widths[k]
		if wd == 0 {continue}
		umax := f32((u64(1) << wd) - 1)
		smax := f32((u64(1) << (wd - 1)) - 1)
		fmt.sbprintf(s, "\t\t{{\n\t\t\tfloat c = %s.%s;\n\t\t\tc = isnan(c) ? 0.0 : c;\n", v, XYZW_STR[k])
		// 0 unorm, 1 snorm, 2 uint, 3 sint
		fmt.sbprintf(s, "\t\t\tuint un = uint((clamp(c, 0.0, 1.0) * %s) + 0.5);\n", gl_flit(umax))
		fmt.sbprintf(s, "\t\t\tfloat sc = clamp(c, -1.0, 1.0) * %s;\n", gl_flit(smax))
		strings.write_string(s, "\t\t\tsc = sc + ((sc >= 0.0) ? 0.5 : -0.5);\n\t\t\tuint sn = uint(int(sc));\n")
		// integer: round half away from zero (Direct3D conversion rules, Xenia), clamped to keep the conversion defined
		fmt.sbprintf(s, "\t\t\tuint ui = uint(clamp(c + 0.5, 0.0, %s));\n", gl_flit(umax))
		strings.write_string(s, "\t\t\tfloat sr = c + ((c >= 0.0) ? 0.5 : -0.5);\n")
		fmt.sbprintf(s, "\t\t\tuint si = uint(int(clamp(sr, %s, %s)));\n", gl_flit(-smax - 1), gl_flit(smax))
		strings.write_string(s, "\t\t\tuint q = (numfmt == 1u) ? sn : un;\n\t\t\tq = (numfmt == 2u) ? ui : q;\n\t\t\tq = (numfmt == 3u) ? si : q;\n")
		fmt.sbprintf(s, "\t\t\t%s = %s | ((q & 0x%Xu) << %du);\n\t\t}}\n", name, name, u32((u64(1) << wd) - 1), shift)
		shift += wd
	}
}

// ---- the module text ----

@(private)
gl_stage_name :: proc(m: Exec_Model) -> string {
	switch m {
	case .Vertex: return "vertex"
	case .Tess_Eval: return "tessellation evaluation"
	case .Fragment: return "fragment"
	case .Compute: return "compute"
	}
	return ""
}

@(private)
gl_assemble :: proc(g: ^G, allocator := context.allocator) -> string {
	sb := strings.builder_make(allocator)
	strings.write_string(&sb, "#version 320 es\n")
	fmt.sbprintf(&sb, "// Xenos microcode -> GLSL ES 3.20 (port/tools/xenos_spirv glsl.odin), ABI %d, %s, %d registers\n", ABI_VERSION, gl_stage_name(g.model), g.n_regs)
	strings.write_string(&sb, GLSL_CONTRACT_NOTE)
	strings.write_string(&sb, "precision highp float;\nprecision highp int;\n")
	switch g.model {
	case .Tess_Eval: strings.write_string(&sb, "layout(triangles, fractional_even_spacing, cw) in;\n")
	case .Compute: strings.write_string(&sb, "layout(local_size_x = 64) in;\n")
	case .Vertex, .Fragment:
	}
	if g.model == .Vertex || g.model == .Tess_Eval {strings.write_string(&sb, "invariant gl_Position;\n")}
	strings.write_string(&sb, strings.to_string(g.defaults))
	strings.write_string(&sb, GLSL_PRELUDE)
	strings.write_string(&sb, g.stage == .Vertex ? GLSL_FLOAT_VS : GLSL_FLOAT_PS)
	if g.stage == .Vertex && g.p.vfetch_count > 0 {strings.write_string(&sb, GLSL_VERTEX_FETCH)}
	if g.p.memexport {strings.write_string(&sb, GLSL_MEMEXPORT)}
	strings.write_string(&sb, strings.to_string(g.decls))
	strings.write_string(&sb, strings.to_string(g.iface))
	strings.write_string(&sb, "\n")
	strings.write_string(&sb, strings.to_string(g.fns))
	strings.write_string(&sb, "void main() {\n")
	strings.write_string(&sb, strings.to_string(g.body))
	strings.write_string(&sb, "}\n")
	return strings.to_string(sb)
}
''')
write('port/tools/xenos_spirv/glsl_helpers.odin', r'''package xenos

import "core:fmt"
import "core:strings"

// GLSL ES backend: the declarations every module shares (the constant blocks of abi.odin as std140 uniform blocks,
// bindings 0-5 as the Vulkan set 0 bindings) and the fixed host modules the GLES backend pairs with translated shaders,
// the GLSL ES forms of helpers.odin / hlsl_helpers.odin: the adaptive tessellation vertex and control shaders and the
// rectangle-list geometry shader. Tessellation and geometry shaders are core in GLSL ES 3.20 (no #extension).

// In every module's header: what the backend must know (shader_pack.h version 5 has the whole contract).
GLSL_CONTRACT_NOTE :: `// GLES backend contract (shader_pack.h, version 5): gl_Position is in the backend's convention (y negated, z from
// D3D's [0, w] to GL's [-w, w]: the backend renders D3D's rows upside down and has no clip control), so
// gl_FragCoord.xy is the D3D pixel position and gl_PointCoord.y runs bottom to top in the D3D image. Macros the
// backend may define: XE_LINKED + XE_LOC_L<n> (interface locations; undefined = disconnected), XE_USER_CLIP +
// XE_LOC_CLIP0 / XE_LOC_CLIP1 (user clip plane distances, discarded below zero), XE_ATTR_<k> (vertex element k's
// attribute location), XE_VS_UNIT_<n> (vertex-stage texture units), XE_ALPHA_TEST (0: no alpha test, no discard),
// XE_TF<n>_3D / XE_TF<n>_STACKED (a tfetch3D's texture kind), XE_ZERO_RULE_MIN (the zero rule's cheaper test),
// XE_ZERO_RULE_OFF (no zero rule: IEEE multiplies), XE_VE_ELEMENT / XE_VE_UNPACK / XE_VE_DENOM / XE_VE_STREAM_W (a vertex
// element's static description as constants).
`

GLSL_PRELUDE :: `layout(std140, binding = 0) uniform XeSystem {
	vec4 xe_ndc_scale;
	vec4 xe_ndc_offset;
	vec4 xe_pixel_scale;
	uvec4 xe_alpha_test;
	vec4 xe_color_exp_bias;
	uvec4 xe_memexport_ranges[4];
	vec4 xe_point;
	uvec4 xe_vertex;
	vec4 xe_tessellation;
	vec4 xe_clip_planes[6];
};
layout(std140, binding = 3) uniform XeBoolLoop {
	uvec4 xe_b[2];
	uvec4 xe_i[8];
};
layout(std140, binding = 4) uniform XeFetch {
	uvec4 xe_f[48];
	uvec4 xe_fetch_derived[32];
};

// SPIR-V OpBitFieldUExtract / OpBitFieldSExtract (offset + count <= 32; count 0 reads 0)
uint xe_ubfe(uint x, uint offset, uint count) {
	return bitfieldExtract(x, int(offset), int(count));
}
int xe_sbfe(uint x, uint offset, uint count) {
	return bitfieldExtract(int(x), int(offset), int(count));
}

// Xenos Endian: 0 none, 1 8in16, 2 8in32, 3 16in32
uvec4 xe_endian_swap(uvec4 w, uint e) {
	uvec4 s1 = ((w & 0x00FF00FFu) << 8u) | ((w >> 8u) & 0x00FF00FFu);
	uvec4 s2 = (s1 << 16u) | (s1 >> 16u);
	uvec4 s3 = (w << 16u) | (w >> 16u);
	uvec4 r = (e == 1u) ? s1 : w;
	r = (e == 2u) ? s2 : r;
	r = (e == 3u) ? s3 : r;
	return r;
}

// componentwise ||
bvec4 xe_or(bvec4 a, bvec4 b) {
	return bvec4(a.x || b.x, a.y || b.y, a.z || b.z, a.w || b.w);
}

// The Xenos zero rule's test (0 * anything = 0): a == 0 || x == 0, exact whatever a NaN does. XE_ZERO_RULE_MIN tests
// min(|a|, |x|) == 0 instead, the SPIR-V form (NMin): ~7% fewer fragment shader cycles on the Mali-G31 (malioc), the
// same result where the driver's min returns the non-NaN operand (IEEE minNum); GLSL ES leaves it undefined.
#if defined(XE_ZERO_RULE_OFF)
#define xe_zero4(a, x) bvec4(false)
#define xe_zero1(a, x) false
#elif defined(XE_ZERO_RULE_MIN)
#define xe_zero4(a, x) equal(min(abs(a), abs(x)), vec4(0.0))
#define xe_zero1(a, x) (min(abs(a), abs(x)) == 0.0)
#else
#define xe_zero4(a, x) xe_or(equal(a, vec4(0.0)), equal(x, vec4(0.0)))
#define xe_zero1(a, x) ((a == 0.0) || (x == 0.0))
#endif

// HLSL saturate (GLSL ES leaves clamp of a NaN to the implementation; Mesa and the Mali saturate it to 0)
float xe_sat(float x) {
	return clamp(x, 0.0, 1.0);
}
vec4 xe_sat(vec4 x) {
	return clamp(x, vec4(0.0), vec4(1.0));
}

`

// The float constants: one name per stage (members of instance-less blocks share the program's uniform namespace, so
// a vertex and a fragment xe_c would be one uniform with two bindings)
GLSL_FLOAT_VS :: `layout(std140, binding = 1) uniform XeFloatVS {
	vec4 xe_c_vs[256];
};
`

GLSL_FLOAT_PS :: `layout(std140, binding = 2) uniform XeFloatPS {
	vec4 xe_c_ps[256];
};
`

GLSL_VERTEX_FETCH :: `layout(std140, binding = 5) uniform XeVertexFetch {
	uvec4 xe_stream[16];
	uvec4 xe_element[32];
	uvec4 xe_unpack[32];
	vec4 xe_denominator[32];
};
// Vertex element k's static description (its element, unpack and denominator entries, its stream's stride and endian
// word): the block's, unless the backend defines these as the draw's constants (its vertex declaration specialized)
#ifndef XE_VE_ELEMENT
#define XE_VE_ELEMENT(k) xe_element[k]
#define XE_VE_UNPACK(k) xe_unpack[k]
#define XE_VE_DENOM(k) xe_denominator[k]
#define XE_VE_STREAM_W(k, w) (w)
#endif
`

// the export ranges: XeSystem.memexport_ranges[e] writes the storage buffer at binding e
GLSL_MEMEXPORT :: `layout(std430, binding = 0) buffer XeMemexport {
	uint words[];
} xe_memexport[4];
`

@(private)
GLSL_HEADER :: "#version 320 es\nprecision highp float;\nprecision highp int;\n"

// The adaptive tessellation vertex shader (as helper_tess_vs): the "index" is a factor's bits (gl_VertexID is the index
// buffer's value), byte-swapped by XeSystem.tessellation.z, + 1, clamped to tessellation.xy.
glsl_helper_tess_vs :: proc(allocator := context.allocator) -> string {
	return strings.clone(GLSL_HEADER + "// the adaptive tessellation vertex shader (port/tools/xenos_spirv glsl_helpers.odin)\n" + GLSL_PRELUDE + `layout(location = 0) out highp float xe_edge_factor;
void main() {
	vec4 tess = xe_tessellation;
	uint endian = floatBitsToUint(tess.z);
	uint w = uint(gl_VertexID);
	uint s8in16 = ((w & 0x00FF00FFu) << 8u) | ((w >> 8u) & 0x00FF00FFu);
	uint s16in32 = (w << 16u) | (w >> 16u);
	uint s8in32 = (s8in16 << 16u) | (s8in16 >> 16u);
	uint r = (endian == 1u) ? s8in16 : w;
	r = (endian == 2u) ? s8in32 : r;
	r = (endian == 3u) ? s16in32 : r;
	float factor = uintBitsToFloat(r) + 1.0;
	xe_edge_factor = clamp(factor, tess.x, tess.y);
}
`, allocator)
}

// The adaptive tessellation control shader (as helper_tess_tcs): guest edge 0 is v0 -> v1, 1 v1 -> v2, 2 v2 -> v0;
// gl_TessLevelOuter 0 is the U0 edge (v1 -> v2), 1 the V0 edge (v2 -> v0), 2 the W0 edge (v0 -> v1); the inner
// level is the least of the edges. One output vertex: the translated tessellation evaluation shader fetches
// everything itself by patch index.
glsl_helper_tess_tcs :: proc(allocator := context.allocator) -> string {
	return strings.clone(GLSL_HEADER + `// the adaptive tessellation control shader (port/tools/xenos_spirv glsl_helpers.odin)
layout(vertices = 1) out;
layout(location = 0) in highp float xe_edge_factor[];
void main() {
	gl_TessLevelOuter[0] = xe_edge_factor[1];
	gl_TessLevelOuter[1] = xe_edge_factor[2];
	gl_TessLevelOuter[2] = xe_edge_factor[0];
	gl_TessLevelOuter[3] = xe_edge_factor[0];
	float m = min(min(xe_edge_factor[0], xe_edge_factor[1]), xe_edge_factor[2]);
	gl_TessLevelInner[0] = m;
	gl_TessLevelInner[1] = m;
}
`, allocator)
}

// The rectangle-list geometry shader for vertex shaders writing `locations` (as helper_rect_gs): the longest edge
// picks the strip order, the fourth vertex is v1 - v0 + v2 for the position, the user clip distances (XE_USER_CLIP)
// and every interpolator of the set the program connects (XE_LOC_L<n>, as the vertex and fragment shaders). Its
// input positions are already in the backend's convention (the vertex shader applied it) and the mirrored corner is
// an affine combination of them (weights 1, -1, 1), so the geometry shader does not apply it again.
glsl_helper_rect_gs :: proc(locations: u32, allocator := context.allocator) -> (text: string, err: string) {
	sb := strings.builder_make(allocator)
	strings.write_string(&sb, GLSL_HEADER)
	fmt.sbprintf(&sb, "// the rectangle-list geometry shader (port/tools/xenos_spirv glsl_helpers.odin), interpolators 0x%08X\n", locations)
	strings.write_string(&sb, "layout(triangles) in;\nlayout(triangle_strip, max_vertices = 4) out;\n")
	for l in u32(0) ..< 32 {
		if locations & (1 << l) == 0 {continue}
		if l >= HLSL_INTERFACE_SLOTS {return "", fmt.tprintf("GLES interface: location %d has no slot", l)}
		fmt.sbprintf(&sb, "#if !defined(XE_LINKED) && !defined(XE_LOC_L%d)\n#define XE_LOC_L%d %d\n#endif\n", l, l, l)
		fmt.sbprintf(&sb, "#ifdef XE_LOC_L%d\nlayout(location = XE_LOC_L%d) in highp vec4 xe_in_l%d[];\nlayout(location = XE_LOC_L%d) out highp vec4 xe_l%d;\n#endif\n", l, l, l, l, l)
	}
	strings.write_string(&sb, "#if !defined(XE_LINKED) && !defined(XE_LOC_CLIP0)\n#define XE_LOC_CLIP0 28\n#define XE_LOC_CLIP1 29\n#endif\n")
	strings.write_string(&sb, "#ifdef XE_USER_CLIP\nlayout(location = XE_LOC_CLIP0) in highp vec4 xe_in_clip0[];\nlayout(location = XE_LOC_CLIP1) in highp vec2 xe_in_clip1[];\n")
	strings.write_string(&sb, "layout(location = XE_LOC_CLIP0) out highp vec4 xe_clip0;\nlayout(location = XE_LOC_CLIP1) out highp vec2 xe_clip1;\n#endif\n")
	strings.write_string(&sb, "void main() {\n")
	// squared edge lengths: [0] 12, [1] 20, [2] 01
	for k in 0 ..< 3 {
		fmt.sbprintf(&sb, "\tvec4 e%d_p0 = gl_in[%d].gl_Position;\n\tvec4 e%d_p1 = gl_in[%d].gl_Position;\n", k, (1 + k) % 3, k, (2 + k) % 3)
		fmt.sbprintf(&sb, "\tfloat e%d_dx = e%d_p1.x - e%d_p0.x;\n\tfloat e%d_dy = e%d_p1.y - e%d_p0.y;\n", k, k, k, k, k, k)
		fmt.sbprintf(&sb, "\tfloat edge%d = (e%d_dx * e%d_dx) + (e%d_dy * e%d_dy);\n", k, k, k, k, k)
	}
	strings.write_string(&sb, "\tint first = ((edge0 > edge1) && (edge0 > edge2)) ? 0 : ((edge1 > edge2) ? 1 : 2);\n")
	strings.write_string(&sb, "\tint vi0 = first;\n")
	for k in 1 ..< 3 {fmt.sbprintf(&sb, "\tint n%d = first + %d;\n\tint vi%d = (n%d < 3) ? n%d : (n%d - 3);\n", k, k, k, k, k, k)}
	for k in 0 ..< 3 {
		for l in u32(0) ..< 32 {
			if locations & (1 << l) == 0 {continue}
			fmt.sbprintf(&sb, "#ifdef XE_LOC_L%d\n\txe_l%d = xe_in_l%d[vi%d];\n#endif\n", l, l, l, k)
		}
		fmt.sbprintf(&sb, "\tgl_Position = gl_in[vi%d].gl_Position;\n", k)
		fmt.sbprintf(&sb, "#ifdef XE_USER_CLIP\n\txe_clip0 = xe_in_clip0[vi%d];\n\txe_clip1 = xe_in_clip1[vi%d];\n#endif\n", k, k)
		strings.write_string(&sb, "\tEmitVertex();\n")
	}
	// c - a + d (v1 - v0 + v2)
	for l in u32(0) ..< 32 {
		if locations & (1 << l) == 0 {continue}
		fmt.sbprintf(&sb, "#ifdef XE_LOC_L%d\n\txe_l%d = (xe_in_l%d[vi1] - xe_in_l%d[vi0]) + xe_in_l%d[vi2];\n#endif\n", l, l, l, l, l)
	}
	strings.write_string(&sb, "\tgl_Position = (gl_in[vi1].gl_Position - gl_in[vi0].gl_Position) + gl_in[vi2].gl_Position;\n")
	strings.write_string(&sb, "#ifdef XE_USER_CLIP\n\txe_clip0 = (xe_in_clip0[vi1] - xe_in_clip0[vi0]) + xe_in_clip0[vi2];\n\txe_clip1 = (xe_in_clip1[vi1] - xe_in_clip1[vi0]) + xe_in_clip1[vi2];\n#endif\n")
	strings.write_string(&sb, "\tEmitVertex();\n\tEndPrimitive();\n}\n")
	return strings.to_string(sb), ""
}
''')

# ---------------------------------------------------------------------------------------------------------------------
# shaderpack --glsl: the version 5 pack.

write('port/tools/shaderpack/glsl.odin', r'''package main

// shaderpack --glsl: the shader pack of version 5, for OpenGL ES 3.2 (the H700's Mali-G31). The retail Xenos
// microcode of the given maps (and executable) translated by port/tools/xenos_spirv's GLSL ES backend (glsl.odin):
// the same shaders, keys and tables as version 3 (xenos.odin), with GLSL ES 3.20 source text as the modules and a
// per-module record of what the GLES backend binds (texture units, attribute and buffer vertex elements, interface
// slots, outputs). Every shader is translated by the SPIR-V backend too and the two Metas must agree field for field
// (dxil_meta_diff), so the version 3 tables mean the same in both packs.
//
// File: the version 3 layout (port/shaders/shader_pack.h) with version 5 and a 120-byte header: the version 3 header,
// then module_format ('GLSL'), glsl_module_offset (s_shader_pack_file_glsl_module[module_count]), glsl_unit_count and
// glsl_unit_offset (s_shader_pack_file_glsl_unit[]). Module code: the GLSL text, UTF-8 (ASCII), NUL-terminated (the
// module table's spirv_size counts the NUL). Modules: the translated shaders, the tessellation vertex and control
// shaders (tess_vs_module / tess_tcs_module) and one rectangle-list geometry shader per vertex shader output set.
// --xenos-modules DIR also writes every module as DIR/<index>.<vert|tesc|tese|geom|frag|comp>; the manifests are
// <out>.tsv (as version 3) and <out>.modules.tsv (the module records).

import "core:fmt"
import "core:hash"
import "core:os"
import "core:slice"
import "core:strings"
import "core:sync"
import "core:thread"
import "core:time"
import "vendor:zlib"
import xenos "../xenos_spirv"

GLSL_PACK_VERSION :: 5
GLSL_HEADER_SIZE :: 120
GLSL_FORMAT :: 0x4C534C47 // "GLSL" little-endian

Glsl_Result :: struct {
	text:   string,
	meta:   xenos.Meta,
	glsl:   xenos.GLSL_Meta,
	error:  string,
	module: int,
}

Glsl_Pool :: struct {
	set:     ^Microcode_Set,
	results: []Glsl_Result,
	next:    int,
}

glsl_translate_worker :: proc(pool: ^Glsl_Pool) {
	for {
		i := sync.atomic_add(&pool.next, 1)
		if i >= len(pool.results) {return}
		s := &pool.set.shaders[i]
		stage: xenos.Stage = s.stage == .PS ? .Pixel : .Vertex
		mask := guest_grid(s)
		r := xenos.translate_shader(s.object, s.ucode, stage, guest_grid = mask)
		gr := xenos.translate_shader_glsl(s.object, s.ucode, stage, guest_grid = mask)
		out := &pool.results[i]
		out.text = gr.text
		out.meta = gr.meta
		out.glsl = gr.glsl
		switch {
		case r.error != "": out.error = fmt.aprintf("SPIR-V: %s", r.error)
		case gr.error != "": out.error = fmt.aprintf("GLSL: %s", gr.error)
		case:
			if d := dxil_meta_diff(&r.meta, &gr.meta); d != "" {out.error = fmt.aprintf("the backends' metadata differ: %s", d)}
		}
		delete(r.words)
		free_all(context.temp_allocator)
	}
}

Glsl_Module :: struct {
	text:       string,
	hash:       u64,
	label:      string,
	glsl:       xenos.GLSL_Meta,
	code:       []u8, // the text and its NUL
	compressed: []u8,
}

@(rodata)
glsl_stage_ext := [6]string{"vert", "tesc", "tese", "geom", "frag", "comp"}

// Translates every shader of the set with the GLSL ES backend (checked against the SPIR-V one) and writes the
// version 5 pack.
glsl_build :: proc(mc: ^Microcode_Set, maps: int) {
	n := len(mc.shaders)
	if n == 0 {fail("no retail shaders in the given maps")}
	t0 := time.tick_now()
	pool := Glsl_Pool{set = mc, results = make([]Glsl_Result, n)}
	threads: [dynamic]^thread.Thread
	for _ in 0 ..< max(opts.jobs, 1) {append(&threads, thread.create_and_start_with_poly_data(&pool, glsl_translate_worker))}
	for th in threads {thread.join(th); thread.destroy(th)}
	clear(&threads)
	translate_time := time.tick_since(t0)
	failed := 0
	by_model: [6]int
	for &r, i in pool.results {
		if r.error != "" {
			failed += 1
			s := &mc.shaders[i]
			fmt.eprintfln("FAIL %016x %s %s: %s", s.hash, stage_name[s.stage], len(s.sources) > 0 ? s.sources[0].name : "?", r.error)
			continue
		}
		by_model[r.meta.model] += 1
	}
	if failed > 0 {fail("%d of %d shaders did not translate (or the backends disagree); no pack written", failed, n)}

	// modules: the translated shaders deduplicated by text, then the helpers
	modules: [dynamic]Glsl_Module
	by_hash: map[u64][dynamic]int
	add_module :: proc(modules: ^[dynamic]Glsl_Module, by_hash: ^map[u64][dynamic]int, text, label: string, glsl: xenos.GLSL_Meta) -> int {
		h := hash.fnv64a(transmute([]u8)text)
		if list, ok := by_hash[h]; ok {
			for mi in list {if modules[mi].text == text {return mi}}
		}
		mi := len(modules)
		code := make([]u8, len(text) + 1)
		copy(code, text)
		append(modules, Glsl_Module{text = text, hash = h, label = label, glsl = glsl, code = code})
		if !(h in by_hash) {by_hash[h] = {}}
		append(&by_hash[h], mi)
		return mi
	}
	for &r, i in pool.results {
		r.module = add_module(&modules, &by_hash, r.text, fmt.aprintf("%s %016x", glsl_stage_ext[int(r.glsl.stage)], mc.shaders[i].hash), r.glsl)
	}
	translated := len(modules)
	tess_vs := add_module(&modules, &by_hash, xenos.glsl_helper_tess_vs(), "tessellation VS", xenos.GLSL_Meta{stage = .Vertex, flags = xenos.GLSL_FLAG_VERTEX_ID})
	tess_tcs := add_module(&modules, &by_hash, xenos.glsl_helper_tess_tcs(), "tessellation TCS", xenos.GLSL_Meta{stage = .Tess_Control})
	rect_masks: [dynamic]u32
	for &r in pool.results {
		if r.meta.model != .Vertex {continue}
		if !slice.contains(rect_masks[:], r.meta.vs_outputs) {append(&rect_masks, r.meta.vs_outputs)}
	}
	slice.sort(rect_masks[:])
	rect_table: [dynamic]u8
	for mask in rect_masks {
		text, err := xenos.glsl_helper_rect_gs(mask)
		if err != "" {fail("rectangle-list GS %08x: %s", mask, err)}
		put32(&rect_table, mask)
		gm := xenos.GLSL_Meta{stage = .Geometry, flags = xenos.GLSL_FLAG_USER_CLIP, inputs = mask, outputs = mask}
		put32(&rect_table, u32(add_module(&modules, &by_hash, text, fmt.aprintf("rectangle-list GS %08x", mask), gm)))
	}
	fmt.printfln("shaderpack --glsl: %d shaders translated by both backends in %v (metadata agrees): %d GLSL modules + %d helpers", n, translate_time, translated, len(modules) - translated)

	// compress (zlib level 9, as version 3)
	Compress_Pool :: struct {
		modules: []Glsl_Module,
		next:    int,
	}
	compress_worker :: proc(pool: ^Compress_Pool) {
		for {
			i := sync.atomic_add(&pool.next, 1)
			if i >= len(pool.modules) {return}
			m := &pool.modules[i]
			bound := zlib.compressBound(zlib.uLong(len(m.code)))
			out := make([]u8, int(bound))
			out_len := zlib.uLongf(bound)
			if zlib.compress2(raw_data(out), &out_len, raw_data(m.code), zlib.uLong(len(m.code)), 9) != zlib.OK {fail("zlib compress2 failed")}
			m.compressed = out[:int(out_len)]
		}
	}
	t1 := time.tick_now()
	cp := Compress_Pool{modules = modules[:]}
	for _ in 0 ..< max(opts.jobs, 1) {append(&threads, thread.create_and_start_with_poly_data(&cp, compress_worker))}
	for th in threads {thread.join(th); thread.destroy(th)}
	compress_time := time.tick_since(t1)

	// the xenos table, by (hash_hi, hash_lo, stage), exactly as version 3
	order := make([]int, n)
	for i in 0 ..< n {order[i] = i}
	context.user_ptr = mc
	slice.sort_by(order, proc(a, b: int) -> bool {
		set := (^Microcode_Set)(context.user_ptr)
		x, y := &set.shaders[a], &set.shaders[b]
		if x.hash >> 32 != y.hash >> 32 {return x.hash >> 32 < y.hash >> 32}
		if u32(x.hash) != u32(y.hash) {return u32(x.hash) < u32(y.hash)}
		return x.stage < y.stage
	})
	st: Strings
	intern(&st, "")
	xtable, textures, elements, defs, streams: [dynamic]u8
	ntex, nel, ndef, nstream: u32
	for i in order {
		s := &mc.shaders[i]
		r := &pool.results[i]
		m := &r.meta
		flags: u32
		if m.kills {flags |= XENOS_FLAG_KILLS}
		if m.memexport {flags |= XENOS_FLAG_MEMEXPORT}
		if m.depth_output {flags |= XENOS_FLAG_DEPTH}
		if m.labels {flags |= XENOS_FLAG_LABELS}
		if m.point_size {flags |= XENOS_FLAG_POINT_SIZE}
		if m.uses_bda {flags |= XENOS_FLAG_BDA}
		if s.stage == .PS {flags |= XENOS_FLAG_GUEST_GRID_MASK | XENOS_FLAG_DISPLAY_GRID_MASK}
		put32(&xtable, u32(s.hash)); put32(&xtable, u32(s.hash >> 32))
		put32(&xtable, u32(r.module))
		append(&xtable, u8(s.stage), u8(m.model), m.param_gen < 0 ? 0xff : u8(m.param_gen), u8(m.color_outputs))
		put32(&xtable, flags)
		put32(&xtable, m.vs_outputs)
		put32(&xtable, m.ps_inputs)
		put32(&xtable, u32(s.size))
		put32(&xtable, intern(&st, len(s.sources) > 0 ? s.sources[0].name : ""))
		put32(&xtable, ntex)
		put16(&xtable, u16(len(m.textures))); put16(&xtable, u16(len(m.elements)))
		put32(&xtable, nel)
		put32(&xtable, ndef)
		put16(&xtable, u16(len(m.defs))); put16(&xtable, u16(len(m.memexport_streams)))
		put32(&xtable, nstream)
		for u in m.textures {append(&textures, u8(u.fetch), u8(u.dim), u8(u.sampler), 0); ntex += 1}
		for e in m.elements {append(&elements, u8(e.usage), u8(e.index), u8(e.group), 0); nel += 1}
		for d in m.defs {
			put32(&defs, d.reg)
			for v in d.value {put32(&defs, v)}
			ndef += 1
		}
		for reg in m.memexport_streams {put32(&streams, reg); nstream += 1}
	}
	align4(&st.data)
	// the GLSL module records (s_shader_pack_file_glsl_module, 32 bytes) and their units (4 bytes each)
	glsl_records, glsl_units: [dynamic]u8
	nunit: u32
	for &m in modules {
		gm := &m.glsl
		if len(gm.units) > 255 {fail("internal: %d units", len(gm.units))}
		append(&glsl_records, u8(gm.stage), u8(len(gm.units)), u8(gm.color_outputs), 0)
		put32(&glsl_records, gm.flags)
		put32(&glsl_records, nunit)
		put32(&glsl_records, gm.outputs)
		put32(&glsl_records, gm.inputs)
		put32(&glsl_records, gm.attributes)
		put32(&glsl_records, gm.buffer_elements)
		put32(&glsl_records, 0)
		for u in gm.units {append(&glsl_units, u.kind, u.fetch, u.variant, u.unit); nunit += 1}
	}
	module_table, blob: [dynamic]u8
	blob_off: u32 = 0
	unique_raw := 0
	for &m in modules {
		put32(&module_table, blob_off)
		put32(&module_table, u32(len(m.compressed)))
		put32(&module_table, u32(len(m.code)))
		put32(&module_table, hash.crc32(m.code))
		put32(&module_table, u32(m.hash))
		put32(&module_table, u32(m.hash >> 32))
		append(&blob, ..m.compressed)
		blob_off += u32(len(m.compressed))
		unique_raw += len(m.code)
	}
	file: [dynamic]u8
	resize(&file, GLSL_HEADER_SIZE)
	module_offset := u32(len(file)); append(&file, ..module_table[:])
	xenos_offset := u32(len(file)); append(&file, ..xtable[:])
	texture_offset := u32(len(file)); append(&file, ..textures[:])
	element_offset := u32(len(file)); append(&file, ..elements[:])
	def_offset := u32(len(file)); append(&file, ..defs[:])
	stream_offset := u32(len(file)); append(&file, ..streams[:])
	rect_offset := u32(len(file)); append(&file, ..rect_table[:])
	glsl_module_offset := u32(len(file)); append(&file, ..glsl_records[:])
	glsl_unit_offset := u32(len(file)); append(&file, ..glsl_units[:])
	string_offset := u32(len(file)); append(&file, ..st.data[:])
	align4(&file)
	blob_offset := u32(len(file)); append(&file, ..blob[:])
	header: [dynamic]u8
	for v in ([?]u32{0x50533348, GLSL_PACK_VERSION, GLSL_HEADER_SIZE, u32(len(file)), xenos.ABI_VERSION, u32(len(modules)), module_offset, u32(n), xenos_offset, ntex, texture_offset, nel, element_offset, ndef, def_offset, nstream, stream_offset, u32(len(st.data)), string_offset, u32(len(blob)), blob_offset}) {put32(&header, v)}
	put32(&header, hash.crc32(file[GLSL_HEADER_SIZE:blob_offset]))
	put32(&header, u32(tess_vs)); put32(&header, u32(tess_tcs))
	put32(&header, u32(len(rect_masks))); put32(&header, rect_offset)
	put32(&header, GLSL_FORMAT)
	put32(&header, glsl_module_offset)
	put32(&header, nunit)
	put32(&header, glsl_unit_offset)
	if len(header) != GLSL_HEADER_SIZE {fail("internal: version 5 header is %d bytes", len(header))}
	copy(file[:GLSL_HEADER_SIZE], header[:])
	if os.write_entire_file(opts.out, file[:]) != nil {fail("cannot write %s", opts.out)}
	if opts.xenos_modules != "" {
		os.make_directory(opts.xenos_modules)
		for &m, mi in modules {
			path := fmt.tprintf("%s/%d.%s", opts.xenos_modules, mi, glsl_stage_ext[m.glsl.stage])
			if !write_file(path, m.text) {fail("cannot write %s", path)}
		}
	}

	// readable manifests: the shaders (as version 3) and the modules (their records)
	mb := strings.builder_make()
	fmt.sbprintln(&mb, "# microcode_fnv64\tstage\tmodel\tmodule\tflags\tparam_gen\tcolor_out\tvs_out\tps_in\ttextures\telements\tdefs\tmemexport_streams\tsource")
	models := [6]string{"vertex", "", "tess_eval", "", "fragment", "compute"}
	dim_names := [4]string{"2d", "3d", "cube", "stacked"}
	for i in order {
		s := &mc.shaders[i]
		r := &pool.results[i]
		m := &r.meta
		fmt.sbprintf(&mb, "%016x\t%s\t%s\t%d\t", s.hash, stage_name[s.stage], models[m.model], r.module)
		fmt.sbprintf(&mb, "%s%s%s%s%s\t%d\t%x\t%x\t%x\t", m.kills ? "k" : "", m.memexport ? "m" : "", m.depth_output ? "d" : "", m.labels ? "l" : "", m.point_size ? "p" : "", m.param_gen, m.color_outputs, m.vs_outputs, m.ps_inputs)
		for u, k in m.textures {fmt.sbprintf(&mb, "%stf%d:%s/%d", k > 0 ? "," : "", u.fetch, dim_names[u.dim & 3], u.sampler)}
		fmt.sbprint(&mb, "\t")
		for e, k in m.elements {fmt.sbprintf(&mb, "%s%v%d", k > 0 ? "," : "", e.usage, e.index)}
		fmt.sbprintf(&mb, "\t%d\t", len(m.defs))
		for reg, k in m.memexport_streams {fmt.sbprintf(&mb, "%sc%d", k > 0 ? "," : "", reg)}
		fmt.sbprintfln(&mb, "\t%s", len(s.sources) > 0 ? s.sources[0].name : "")
	}
	write_file(strings.concatenate({opts.out, ".tsv"}), strings.to_string(mb))
	// every tag (or executable offset) each shader comes from: a template's or explicit shader's vertex and pixel
	// shaders share one, which pairs them (tools/glsl_check/pairs.py)
	ms := strings.builder_make()
	fmt.sbprintln(&ms, "# microcode_fnv64\tstage\tmodule\tsources (|-separated)")
	for i in order {
		s := &mc.shaders[i]
		fmt.sbprintf(&ms, "%016x\t%s\t%d\t", s.hash, stage_name[s.stage], pool.results[i].module)
		for src, k in s.sources {fmt.sbprintf(&ms, "%s%s", k > 0 ? "|" : "", src.name)}
		fmt.sbprintln(&ms)
	}
	write_file(strings.concatenate({opts.out, ".sources.tsv"}), strings.to_string(ms))
	mm := strings.builder_make()
	fmt.sbprintln(&mm, "# module\tstage\tflags\tcolor_out\toutputs\tinputs\tattributes\tbuffer_elements\tunits(kind:fetch/variant@unit)\tglsl_bytes\tcompressed\tlabel")
	unit_kinds := [6]string{"2d", "3d", "cube", "stacked", "vbuf", "ssbo"}
	for &m, mi in modules {
		gm := &m.glsl
		fmt.sbprintf(&mm, "%d\t%s\t%x\t%x\t%x\t%x\t%x\t%x\t", mi, glsl_stage_ext[gm.stage], gm.flags, gm.color_outputs, gm.outputs, gm.inputs, gm.attributes, gm.buffer_elements)
		for u, k in gm.units {fmt.sbprintf(&mm, "%s%s:%d/%d@%d", k > 0 ? "," : "", unit_kinds[min(int(u.kind), 5)], u.fetch, u.variant, u.unit)}
		fmt.sbprintfln(&mm, "\t%d\t%d\t%s", len(m.code), len(m.compressed), m.label)
	}
	write_file(strings.concatenate({opts.out, ".modules.tsv"}), strings.to_string(mm))

	// what the GLES limits care about (per module): texture units, attributes, interface slots
	max_units, max_attrs, max_out, max_in, with_buffers, with_attrs, need_select: int
	for &m in modules[:translated] {
		gm := &m.glsl
		max_units = max(max_units, xenos.glsl_active_units(gm))
		if len(gm.units) > 16 {need_select += 1}
		max_attrs = max(max_attrs, int(popcount(gm.attributes)))
		max_out = max(max_out, int(popcount(gm.outputs)))
		max_in = max(max_in, int(popcount(gm.inputs)))
		if gm.buffer_elements != 0 {with_buffers += 1}
		if gm.attributes != 0 {with_attrs += 1}
	}
	stages: [2]int
	for &s in mc.shaders {stages[min(int(s.stage), 1)] += 1}
	fmt.printfln("shaderpack --glsl: %d maps: %d unique retail shaders (vs %d, ps %d): vertex %d, tessellation evaluation %d, fragment %d, compute %d", maps, n, stages[0], stages[1], by_model[0], by_model[2], by_model[4], by_model[5])
	fmt.printfln("shaderpack --glsl: modules: at most %d active texture units (%d modules need XE_TF<n>_3D / _STACKED to stay within 16), %d attributes, %d outputs, %d inputs; %d read vertex attributes, %d vertex buffers", max_units, need_select, max_attrs, max_out, max_in, with_attrs, with_buffers)
	fmt.printfln("shaderpack --glsl: %s: %d modules (%d translated + tess VS/TCS + %d rectangle-list GS), GLSL %.1f MB, %.2f MB compressed in %v; pack %.2f MB (version %d, ABI %d)", opts.out, len(modules), translated, len(rect_masks), f64(unique_raw) / 1e6, f64(len(blob)) / 1e6, compress_time, f64(len(file)) / 1e6, GLSL_PACK_VERSION, xenos.ABI_VERSION)
}

@(private = "file")
popcount :: proc(x: u32) -> u32 {
	n: u32
	for v := x; v != 0; v &= v - 1 {n += 1}
	return n
}
''')

patch('port/tools/shaderpack/main.odin',
      ('//     --dxil-work DIR  with --dxil: sources, containers, DXC logs and the compile cache (default tmp/shaders-work/dxil)\n',
       '//     --dxil-work DIR  with --dxil: sources, containers, DXC logs and the compile cache (default tmp/shaders-work/dxil)\n'
       '//     --glsl           build the version 5 pack for OpenGL ES 3.2 instead (glsl.odin): every retail shader translated\n'
       '//                      by port/tools/xenos_spirv\'s GLSL ES backend (checked against its SPIR-V translation), GLSL ES\n'
       '//                      3.20 text as the modules (default --out tmp/shaders-work/halo3_shaders_glsl.pack); takes the\n'
       '//                      --xenos options (--xenos-modules DIR writes DIR/<module>.<vert|tesc|tese|geom|frag|comp>)\n'),
      ('	dxil_work: string, // --dxil-work DIR\n',
       '	dxil_work: string, // --dxil-work DIR\n'
       '	glsl:      bool, // --glsl: the version 5 pack, the retail microcode translated to GLSL ES 3.20 (glsl.odin)\n'),
      ('		case "--dxil-work": opts.dxil_work = value(args, &i)\n',
       '		case "--dxil-work": opts.dxil_work = value(args, &i)\n'
       '		case "--glsl": opts.glsl = true\n'),
      ('[--executable F] [--xenos] [--xenos-abi 5|6] [--progress])", a)',
       '[--executable F] [--xenos] [--xenos-abi 5|6] [--dxil] [--glsl] [--progress])", a)'),
      ('	if opts.xenos && opts.dxil {fail("give either --xenos or --dxil")}\n	mc.keep_code = opts.xenos || opts.dxil\n',
       '	if int(opts.xenos) + int(opts.dxil) + int(opts.glsl) > 1 {fail("give one of --xenos, --dxil and --glsl")}\n'
       '	mc.keep_code = opts.xenos || opts.dxil || opts.glsl\n'),
      ('	if opts.dxil && !opts.out_given {opts.out = "tmp/shaders-work/halo3_shaders_dxil.pack"}\n',
       '	if opts.dxil && !opts.out_given {opts.out = "tmp/shaders-work/halo3_shaders_dxil.pack"}\n'
       '	if opts.glsl && !opts.out_given {opts.out = "tmp/shaders-work/halo3_shaders_glsl.pack"}\n'),
      ('		if !opts.xenos && !opts.dxil && !map_read_shaders(&m, &sh) {os.exit(2)}\n',
       '		if !opts.xenos && !opts.dxil && !opts.glsl && !map_read_shaders(&m, &sh) {os.exit(2)}\n'),
      ('		dxil_build(&mc, len(paths))\n		return\n	}\n',
       '		dxil_build(&mc, len(paths))\n		return\n	}\n'
       '	if opts.glsl {\n'
       '		// version 5: as version 3, through the GLSL ES backend (glsl.odin)\n'
       '		if mc.errors > 0 {fmt.eprintfln("shaderpack --glsl: %d retail shader elements could not be read (left out)", mc.errors)}\n'
       '		if opts.executable != "" {\n'
       '			n, ok := microcode_read_executable(opts.executable, &mc)\n'
       '			if !ok {os.exit(2)}\n'
       '			fmt.printfln("shaderpack: %s: %d embedded shader functions", opts.executable, n)\n'
       '		}\n'
       '		fmt.printfln("shaderpack --glsl: read %d maps in %v", len(paths), time.since(start_maps))\n'
       '		glsl_build(&mc, len(paths))\n'
       '		return\n'
       '	}\n'))

# ---------------------------------------------------------------------------------------------------------------------
# The pack format: version 5.

patch('port/shaders/shader_pack.h',
      ('uint32_t shader_pack_xenos_point_gs(const s_shader_pack *pack);\nuint32_t shader_pack_xenos_root_signature(const s_shader_pack *pack);\n',
       'uint32_t shader_pack_xenos_point_gs(const s_shader_pack *pack);\nuint32_t shader_pack_xenos_root_signature(const s_shader_pack *pack);\n'
       r'''
/* ---- version 5: the same retail Xenos microcode translated to GLSL ES 3.20, for OpenGL ES 3.2 (the H700's Mali-G31) ----
 *
 * port/tools/shaderpack --glsl (shaderpack glsl.odin; port/tools/xenos_spirv glsl.odin, glsl_io.odin,
 * glsl_helpers.odin, the GLSL ES form of the HLSL backend). The version 3 layout and tables (shaders, keys, texture
 * uses, vertex elements, literal constants, memexport registers and the rectangle-list table mean what they mean in
 * version 3; module indices are this pack's), a 120-byte header (s_shader_pack_file_header_v5) and GLSL ES source text
 * as the modules: ASCII, NUL-terminated, s_shader_pack_file_module's spirv_size counting the NUL. Modules: the
 * translated shaders (vertex; fragment; compute for the memexport-only vertex shaders; tessellation evaluation for
 * the water), the tessellation vertex and control shaders (tess_vs_module / tess_tcs_module) and one rectangle-list
 * geometry shader per vertex shader output set (no point geometry shader: GLES has point sprites). Every module has a
 * record (s_shader_pack_file_glsl_module, indexed like the module table) and a list of texture units and buffers
 * (s_shader_pack_file_glsl_unit). shader_pack.cpp reads versions 2-4; a version 5 reader takes the version 3 path with
 * sizeof(s_shader_pack_file_header_v5), checks module_format, and returns a module's text (last byte NUL) instead of
 * checking a SPIR-V / DXBC magic.
 *
 * File layout (little-endian, 4-byte aligned): header | module table | xenos table | texture uses | vertex elements |
 * literal constants | memexport stream registers | rectangle-list geometry shaders | GLSL module records | GLSL units
 * | string table | blob. table_crc32 covers [header_size, blob_offset) as in version 3.
 *
 * The shader contract (each module's header comment repeats the essentials):
 *  - `#version 320 es`, highp float and int. std140 uniform blocks with the members of xenos_spirv_abi.h's blocks:
 *    binding 0 XeSystem, 1 XeFloatVS, 2 XeFloatPS, 3 XeBoolLoop, 4 XeFetch, 5 XeVertexFetch (a module declares the
 *    blocks it may use; XeSystem / XeBoolLoop / XeFetch always). The float banks are named per stage (xe_c_vs,
 *    xe_c_ps): instance-less block members share a program's uniform namespace.
 *  - Textures: a unit of kind 0-3 is a sampler2D / sampler3D / samplerCube / sampler2DArray of fetch constant `fetch`
 *    with sampler variant `variant`: the image of binding XE_BINDING_TEX_<kind> + fetch and the sampler state of binding
 *    XE_BINDING_SAMPLER + XE_SAMPLER_VARIANT_STRIDE * variant + fetch go to that unit. Fragment and compute shaders use
 *    `layout(binding = unit)`; vertex and tessellation evaluation shaders `layout(binding = XE_VS_UNIT_<unit>)`, a
 *    macro defaulting to `unit` that the backend defines to place them after the fragment shader's units (GLSL ES
 *    layout qualifiers take integer literals only). A tfetch3D has a 3D and a 2D-array unit of its fetch constant.
 *    No comparison samplers. GLES samplers have no LOD bias: the shaders add the fetch constant's (XeFetch dword 4
 *    bits 12-21, signed, 1/32) to every fetch's LOD themselves (gradient fetches scale their gradients by 2^bias), as
 *    Vulkan's mipLodBias would; the backend's samplers carry the min / max LOD only.
 *  - Vertex fetch, element k of the vertex shader's container (XeVertexFetch.element[k]):
 *    - read at the vertex index (bit k of `attributes`): `layout(location = XE_ATTR_<k>) in highp uvec4 xe_attr_<k>`
 *      (macro default k), the element's first 16 bytes at the vertex: glVertexAttribIFormat(4, GL_UNSIGNED_INT,
 *      element offset) on the element's stream with its stride. The vertex index is gl_VertexID + XeSystem.vertex.x,
 *      so the backend draws with the base vertex and leaves vertex.x 0, or offsets the binding by vertex.x * stride.
 *      Words past XeVertexFetch.stream[s].z (size) read zero in the shader; the backend keeps the fetch itself in bounds.
 *    - read at any other index (bit k of `buffer_elements`): a unit of kind 4, `uniform highp usamplerBuffer
 *      xe_vertex_buffer_<k>` (R32UI; vertex and tessellation evaluation shaders), or in compute shaders a binding of
 *      kind 5, `readonly buffer XeVertexBuffer<k> { uint xe_vb<k>[]; }` at storage binding `unit`. The backend binds
 *      element k's stream (a window of at most 65536 texels for kind 4) and puts the byte offset of vertex 0 from the
 *      window's start in that stream's XeVertexFetch.stream[s].x (a multiple of 4).
 *    - element 31 (a vfetch outside the container's list) reads zeros, with no binding.
 *    Then the words decode as in the other backends (the endian swap of stream[s].w, xe_unpack[k], xe_denominator[k]).
 *  - Interface: VS / TES outputs and FS inputs are the HLSL interface slots: bit n of `outputs` / `inputs` is
 *    `vec4 xe_l<n>` at `layout(location = XE_LOC_L<n>)` (n = abi.odin interface_location, 0-27). Without XE_LINKED
 *    each defaults to n (XE_LOC_CLIP0 / 1 to 28 / 29): standalone compiles, and links on Mesa, but not on the Mali (60
 *    FS input components: 15 locations). To link a pair the backend defines XE_LINKED and XE_LOC_L<n> = 0, 1, ... for
 *    the slots in vs.outputs & ps.inputs; a slot it leaves undefined is disconnected: that VS output becomes a private
 *    variable, that FS input reads zero (as D3D12's zeroed interface; GLES would refuse to link an unfed FS input). A
 *    rectangle-list GS has outputs = inputs = the vertex shader's output set and takes the same defines.
 *  - User clip planes (no clip distances on the Mali): with XE_USER_CLIP defined (and XE_LOC_CLIP0 / XE_LOC_CLIP1 under
 *    XE_LINKED), VS / TES write the six plane distances as `vec4 xe_clip0` and `vec2 xe_clip1`, the GS passes them on,
 *    and the FS discards a fragment where one is below zero (XeSystem.clip_planes: zero for a disabled plane). Without
 *    it there is no user clipping and no cost. Every VS / TES / FS / GS module honours it (flag user_clip).
 *  - Position: gl_Position is y-negated and its z remapped from D3D's [0, w] to GL's [-w, w] after the translator's
 *    NDC scale and offset (invariant, computed `precise`): the backend renders D3D's row 0 into GL's row 0 (upside down
 *    in GL terms), flips the front-face winding, and has no clip control. gl_FragCoord.xy is then the D3D pixel
 *    position (VPOS) as is, gl_FrontFacing D3D's front face, and sprite coordinates are (s, 1 - t) of gl_PointCoord.
 *    The rectangle-list GS passes positions through (affine combinations of converted ones are converted).
 *  - gl_PointSize when the point_size flag is set (host pixels: oPts clamped to XeSystem.point.xy / pixel_scale.x).
 *  - Alpha test (flag alpha_test, fragment shaders writing color 0): compiled while XE_ALPHA_TEST is non-zero (default
 *    1, the dynamic test of XeSystem.alpha_test); a backend may compile an XE_ALPHA_TEST 0 variant for draws without
 *    alpha test, which keeps `discard` (and so Mali early ZS / forward pixel kill) out of them.
 *  - Fragment outputs: bit i of color_outputs is `layout(location = i) out highp vec4 xe_color_i`; flag depth:
 *    gl_FragDepth. Kill instructions `discard`.
 *  - The Xenos zero rule (0 * anything = 0) tests a == 0 || x == 0 (exact whatever min does with a NaN); with
 *    XE_ZERO_RULE_MIN it tests min(|a|, |x|) == 0 as the SPIR-V does (NMin), ~7% fewer fragment cycles on the Mali-G31
 *    by malioc, the same result where the driver's min returns the non-NaN operand (to be checked on the device).
 *  - Memexport (flag memexport; compute and pixel shaders): `buffer XeMemexport { uint words[]; } xe_memexport[4]` at
 *    storage bindings 0-3; XeSystem.memexport_ranges[e].z is the byte offset in the buffer at binding e (D3D12's u0-u3).
 *    Compute shaders are local_size_x 64, one invocation per guest vertex (XeSystem.vertex.y / .z as in version 3).
 *  - Tessellation (the water): tess VS (gl_VertexID = a factor's bits; out float at location 0) -> tess TCS (vertices
 *    1) -> the translated TES (triangles, fractional_even_spacing, cw; patch index gl_PrimitiveID + XeSystem.vertex.x)
 *    -> FS. Tessellation and geometry shaders are core GLSL ES 3.20. */

#define SHADER_PACK_VERSION_XENOS_GLSL 5u
#define SHADER_PACK_MODULE_FORMAT_GLSL 0x4c534c47u /* "GLSL": GLSL ES 3.20 source text, NUL-terminated (version 5) */

struct s_shader_pack_file_header_v5 {
    struct s_shader_pack_file_header_v3 v3; /* version SHADER_PACK_VERSION_XENOS_GLSL, header_size 120 */
    uint32_t module_format;       /* SHADER_PACK_MODULE_FORMAT_GLSL */
    uint32_t glsl_module_offset;  /* s_shader_pack_file_glsl_module[module_count] */
    uint32_t glsl_unit_count;
    uint32_t glsl_unit_offset;    /* s_shader_pack_file_glsl_unit[glsl_unit_count] */
};

/* The GLES stage of a module (the version 3 model values, plus the helper stages). */
enum e_shader_pack_glsl_stage {
    k_shader_pack_glsl_vertex = 0,
    k_shader_pack_glsl_tess_control = 1,
    k_shader_pack_glsl_tess_eval = 2,
    k_shader_pack_glsl_geometry = 3,
    k_shader_pack_glsl_fragment = 4,
    k_shader_pack_glsl_compute = 5,
};

enum e_shader_pack_glsl_flags {
    k_shader_pack_glsl_depth = 1,       /* writes gl_FragDepth */
    k_shader_pack_glsl_discard = 2,     /* can discard: kill instructions, or the alpha test while XE_ALPHA_TEST */
    k_shader_pack_glsl_point_size = 4,  /* writes gl_PointSize */
    k_shader_pack_glsl_memexport = 8,   /* storage buffers xe_memexport[4] at bindings 0-3 */
    k_shader_pack_glsl_alpha_test = 16, /* has the XE_ALPHA_TEST alpha test (writes color 0) */
    k_shader_pack_glsl_user_clip = 32,  /* honours XE_USER_CLIP (xe_clip0 / xe_clip1) */
    k_shader_pack_glsl_param_gen = 64,  /* reads gl_FragCoord, gl_FrontFacing, gl_PointCoord (the Xenos param gen) */
    k_shader_pack_glsl_vertex_id = 128, /* reads gl_VertexID (+ XeSystem.vertex.x) */
};

enum e_shader_pack_glsl_unit_kind {
    k_shader_pack_glsl_unit_2d = 0,            /* sampler2D (fetch constant, variant) */
    k_shader_pack_glsl_unit_3d = 1,            /* sampler3D */
    k_shader_pack_glsl_unit_cube = 2,          /* samplerCube */
    k_shader_pack_glsl_unit_stacked = 3,       /* sampler2DArray (a stacked "3D" fetch constant) */
    k_shader_pack_glsl_unit_vertex_buffer = 4, /* usamplerBuffer xe_vertex_buffer_<fetch = vertex element> (R32UI) */
    k_shader_pack_glsl_unit_storage_vertex_buffer = 5, /* compute: XeVertexBuffer<fetch> at storage binding `unit` */
};

struct s_shader_pack_file_glsl_module {
    uint8_t  stage;               /* e_shader_pack_glsl_stage */
    uint8_t  unit_count;          /* s_shader_pack_file_glsl_unit[first_unit .. first_unit + unit_count) */
    uint8_t  color_outputs;       /* bit i: xe_color_i at location i */
    uint8_t  reserved0;
    uint32_t flags;               /* e_shader_pack_glsl_flags */
    uint32_t first_unit;
    uint32_t outputs;             /* interface slots written: bit n = xe_l<n> at XE_LOC_L<n> (VS, TES, GS) */
    uint32_t inputs;              /* interface slots read (FS, GS) */
    uint32_t attributes;          /* bit k: vertex element k through xe_attr_<k> at XE_ATTR_<k> */
    uint32_t buffer_elements;     /* bit k: vertex element k through its unit of kind 4 or 5 */
    uint32_t reserved1;
};

struct s_shader_pack_file_glsl_unit {
    uint8_t kind;                 /* e_shader_pack_glsl_unit_kind */
    uint8_t fetch;                /* texture fetch constant 0..31 (kinds 0-3) or vertex element 0..30 (kinds 4, 5) */
    uint8_t variant;              /* XE_SAMPLER_* variant (kinds 0-3) */
    uint8_t unit;                 /* texture unit (vertex stages: XE_VS_UNIT_<unit>), or storage binding (kind 5) */
};

#ifdef __cplusplus
static_assert(sizeof(s_shader_pack_file_header_v5) == 120, "version 5 header");
static_assert(sizeof(s_shader_pack_file_glsl_module) == 32, "version 5 module record");
static_assert(sizeof(s_shader_pack_file_glsl_unit) == 4, "version 5 unit");
#endif

/* Version 5: a module's record and its units (record->unit_count of them); 0 for other versions or a bad index. The
 * module's text is shader_pack_module_code's (NUL-terminated; out_size_bytes counts the NUL). */
int shader_pack_glsl_module(const s_shader_pack *pack, uint32_t module_index,
                            const struct s_shader_pack_file_glsl_module **out_record,
                            const struct s_shader_pack_file_glsl_unit **out_units);
/* Frees a module's decompressed code (shader_pack_module_code's cache; decompressed again on the next call). The GLES
 * backend's modules are text it needs only while compiling: 144 MB for the whole pack. */
void shader_pack_module_release(s_shader_pack *pack, uint32_t module_index);
'''))

# The 2D fetches' size reciprocals (gl_fetch_coords_2d): xe_fetch_derive fills derived[n].z / .w, unused (zero) so far.
patch('port/shaders/xenos_spirv_abi.h',
      (""" * fetch: x = the result components (bit c) that are degammaed (GPUSIGN_GAMMA through the swizzle), y = 2^exp_adjust
 * as float bits; z, w zero. */""",
       """ * fetch: x = the result components (bit c) that are degammaed (GPUSIGN_GAMMA through the swizzle), y = 2^exp_adjust
 * as float bits; z, w = 1 / width and 1 / height of dword 2 read as a 2D size, as float bits (the GLSL 2D fetches). */"""),
      ("""    out[0] = mask;
    out[1] = (uint32_t)(127 + exp_adjust) << 23;
    out[2] = 0;
    out[3] = 0;
}""", """    out[0] = mask;
    out[1] = (uint32_t)(127 + exp_adjust) << 23;
    union { float f; uint32_t u; } rcp_width, rcp_height;
    rcp_width.f = 1.0f / (float)((constant[2] & 0x1FFFu) + 1u);
    rcp_height.f = 1.0f / (float)(((constant[2] >> 13) & 0x1FFFu) + 1u);
    out[2] = rcp_width.u;
    out[3] = rcp_height.u;
}"""))

# New files enter `git diff` as intent-to-add.
subprocess.run(['git', '-C', REPO, 'add', '-N', 'port/tools/xenos_spirv/glsl.odin', 'port/tools/xenos_spirv/glsl_io.odin',
                'port/tools/xenos_spirv/glsl_helpers.odin', 'port/tools/shaderpack/glsl.odin'], check=True)
print('patch_gles_shaders: done')
