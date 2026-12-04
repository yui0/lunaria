/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * The GL entry points the guest queues instead of trapping for.
 *
 * Each is a void call that only sets state of the calling thread's context
 * (a binding, a uniform, a viewport, an enable bit) and takes integers or a
 * small array.  The guest appends the call to its thread's ring (guest.c) and
 * the emulator replays the ring, in order, ahead of the thread's next call into
 * the host -- any call at all, so a draw, a query or a buffer upload always sees
 * every earlier state change, exactly as if each had trapped.  Calls that
 * return a value, read or write client memory beyond a copied array, draw, or
 * touch objects other contexts can see are not here: they stay traps.
 *
 * This file is read by both sides and fixes the order of lunaria_glq_ids[]:
 * the emulator writes each entry's SVC number there at load, the guest indexes
 * it.  Integer arguments only (a float would travel in a vector register).
 */

/* X(name, number of integer arguments) */
#define LUN_GLQ_PLAIN(X) \
  X(glBindBuffer, 2) X(glBindTexture, 2) X(glActiveTexture, 1) X(glUseProgram, 1) \
  X(glBindSampler, 2) X(glEnableVertexAttribArray, 1) X(glDisableVertexAttribArray, 1) \
  X(glVertexAttribDivisor, 2) X(glVertexAttribPointer, 6) X(glScissor, 4) X(glViewport, 4) \
  X(glEnable, 1) X(glDisable, 1) X(glBlendFunc, 2) X(glBlendFuncSeparate, 4) X(glDepthMask, 1) \
  X(glColorMask, 4) X(glCullFace, 1) X(glFrontFace, 1) X(glDepthFunc, 1) X(glStencilFunc, 3) \
  X(glStencilOp, 3) X(glStencilMask, 1) X(glBindFramebuffer, 2) X(glBindRenderbuffer, 2) \
  X(glBindVertexArray, 1) X(glPixelStorei, 2) X(glTexParameteri, 3) X(glSamplerParameteri, 3) \
  X(glUniform1i, 2) X(glBlendEquation, 1)

/* X(name, index of the pointer argument, index of the element count, bytes per element) */
#define LUN_GLQ_ARRAY(X) \
  X(glUniform4fv, 2, 1, 16) X(glUniform4iv, 2, 1, 16) X(glUniform4uiv, 2, 1, 16) \
  X(glUniform1fv, 2, 1, 4) X(glUniform2fv, 2, 1, 8) X(glUniform3fv, 2, 1, 12) \
  X(glUniformMatrix4fv, 3, 1, 64)

/* The ring: two header words (words used, busy flag), then entries of
 * {svc number | data bytes << 32, a0..a5, data padded to 8 bytes}. */
#define LUN_GLQ_RING_BYTES 262144u
#define LUN_GLQ_SLOT 3                 /* TLS_SLOT_OPENGL of bionic's thread block */
#define LUN_GLQ_MAX_DATA 2048u
