/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's TA (sgx545_ta.c) and 3D (sgx545_3d.c), behind sgx545.c's core
 * operations. The TA bins into pixel.h's scene; the 3D draws a scene.
 */
#ifndef SGXEMU_SGX545_H
#define SGXEMU_SGX545_H

#include "pixel.h"
#include "usse1.h"

/* sgx545_ta.c: a write to a register the TA acts on (true if it took it), the kicked
 * work, the scene a render draws, and the TA's side of an emit (t1, t3). */
bool sgxemu_ta545_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v);
bool sgxemu_ta545_pending(const struct sgxemu *e);
void sgxemu_ta545_run(struct sgxemu *e);
const struct sgxemu_ta_scene *sgxemu_ta545_scene(const struct sgxemu *e);
void sgxemu_ta545_drawn(struct sgxemu *e);
bool sgxemu_ta545_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em);
void sgxemu_ta545_free(struct sgxemu *e);

/* sgx545_3d.c: the same for the 3D, whose side of an emit is t0 (the pixel event's) */
bool sgxemu_3d545_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v);
bool sgxemu_3d545_pending(const struct sgxemu *e);
void sgxemu_3d545_use_reset(struct sgxemu *e);
void sgxemu_3d545_run(struct sgxemu *e);
bool sgxemu_3d545_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em);
void sgxemu_3d545_free(struct sgxemu *e);

#endif /* SGXEMU_SGX545_H */
