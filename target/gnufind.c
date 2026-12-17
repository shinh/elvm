/*
 * GNU find backend for ELVM (pure find execution, zero shell computation).
 *
 * ============================================================================
 * 1. Execution-Purity Guarantees (find-only, no shell features, no other exec)
 * ============================================================================
 *
 * - Minimal shell preamble:
 *   The emitted script begins with a small `#!/bin/bash` preamble before
 *   `# Main program` that runs `set -f` (disabling pathname globbing) and,
 *   when the environment variable `GF_UNSAFE` is unset, selects a parent
 *   directory (`GF_TMPDIR` > `TMPDIR` > `/dev/shm` > `/tmp`), creates and
 *   enters an isolated scratch directory via `mktemp -d`, and registers an
 *   `EXIT` cleanup trap. Setting `GF_UNSAFE=1` in an empty scratch directory
 *   skips directory setup and the `EXIT` trap.
 *
 * - Zero shell computation after `# Main program`:
 *   Everything after `# Main program` is a flat list of standalone `find`
 *   commands: initialization invocations creating scratch files, initial
 *   memory buckets, and instruction ROM files, 1 main VM loop reading the
 *   worklist file `loop` (`find -O0 -files0-from loop ...`), and a final
 *   `find -quit`. After `# Main program`, no shell pipes (`|`), redirections
 *   (`<`, `>`), command substitutions, variable or arithmetic expansions
 *   (`$`), shell conditionals or loops, logical operators (`&&`, `||`),
 *   unescaped `;`/`()`, or double quotes are emitted. All state is stored in
 *   regular files (their byte sizes, contents, or existence) inside the
 *   scratch directory, and all control flow is expressed with `find` boolean
 *   predicates (`-a`, `-o`, `!`, `\( \)`, `,`), `-quit`, and `-files0-from`.
 *
 * - Guarantee that nothing other than `find` is ever exec'd:
 *   Every `-exec` action in the generated script is emitted through `GF_EXEC`
 *   (`"-exec find "`) with a literal `find` `argv[0]`; dynamic data never
 *   appears in command position. All file arguments to `-fprintf`, `-fprint`,
 *   `-fprint0`, `-files0-from` (except `-` for stdin when `GETC` is used),
 *   and `-delete` are relative paths within the scratch directory (no leading
 *   `/` or `..`), and neither the main loop nor sub-invocations recursively
 *   scan `.`. Consequently, every `execve` call after `# Main program`
 *   executes `find`. This can be verified mechanically under
 *   `strace -f -e trace=execve`, either by running the script with
 *   `GF_UNSAFE=1` and a `PATH` containing only GNU `find`, or by executing
 *   each standalone `find` command after `# Main program` directly via
 *   `execve("/usr/bin/find", ...)` without any shell process.
 *
 * - Input/output:
 *   `PUTC` outputs bytes via `find`'s `-printf`. When `GETC` is used, stdin is
 *   ingested once by `find -files0-from - -fprintf input '%f\0'` (expecting
 *   NUL-delimited decimal byte tokens `0`..`255`) and consumed one token per
 *   `GETC` via `find -files0-from input`.
 *
 * ============================================================================
 * 2. Core Algorithms and Design Ideas
 * ============================================================================
 *
 * - Stored-program instruction ROM and O(1) main `find` loop:
 *   * Rather than compiling every EIR instruction into an outer `find` AST
 *     branch (which would grow both `argv` beyond Linux's 2 MB `ARG_MAX` and
 *     outer `VmData` to hundreds of megabytes on 8cc programs linking libc),
 *     `target_gnufind` emits a stored-program VM. Every non-`DUMP` EIR
 *     instruction `0..N-1` (plus an implicit `EXIT` sentinel at `N`) is stored
 *     in small ROM files (`oa.<hex>` of size `0..57` for opcode, `od.<hex>` of
 *     size `0..5` for destination register, and 4-bit nibble files
 *     `i0..i5.<hex>`, `k0..k3.<hex>`, plus `k4.<hex>` when `N >= 65536`)
 *     created by batched startup `find . -maxdepth 0 -fprintf ...` invocations
 *     (self-moves `MOV r, r` use `GF_VM_NOP` to avoid `-fprintf` self-truncation
 *     in `COMMIT`). When indirect jumps (`JMP reg` / `JCC reg`) exist, an
 *     `orig_pc -> rom_idx` table (`ja..jd.<hex>`, plus `je.<hex>` when
 *     `N >= 65536`) is emitted in the same way. No IR optimization, dead-code
 *     elimination, or `#{push:}` profiler-marker inspection is performed.
 *   * The regular file `;` encodes the VM micro-operation state directly in
 *     its byte size (`1..238`, via `-fprintf FILE '%<N>.0f'` where `.0`
 *     truncates `%f` and pads to width `N`, or `''` for `N = 0`). The current
 *     16-bit (or 20-bit) ROM index lives in nibble files `p0..p3` (`p4`).
 *     `GF_M_PC_FMT` formats the ROM filenames for the current PC into `pc.f`
 *     in one `find -O0 -files0-from p.list` and precomputes `q0 = (p0+1)&15`
 *     (routing `p0 == 15` carries through `GF_M_PC_CARRY`); `GF_M_FETCH`
 *     reads `pc.f` in one `find`, copies `q0 -> p0`, decodes opcode, `td`,
 *     24-bit operand (`r6.0..r6.5`), and branch target (`j0..j3`/`j4`), and
 *     dispatches `GF_M_VM_BASE + op`. Every non-jumping instruction simply
 *     returns by setting `; = GF_M_PC_FMT`.
 *
 * - Amortized O(1) infinite worklist loop (`loop`, `e`, `s`, `t.lp`) and
 *   constant O(1) outer `VmData`:
 *   * The outer VM runs `find -O0 -files0-from loop`, reading NUL-separated
 *     `;` tokens. The worklist `loop` starts as `'e\0'` (referencing the
 *     empty end-marker file `e`); upon reaching `e`, `gf_emit_eof_handle`
 *     maps `e -> s\0e\0` and each empty separator file `s -> s\0s\0` into
 *     scratch list `t.lp`, then rewrites `loop` from offset 0 with
 *     `GF_LOOP_BATCH` (64) `;` entries per `s`. Because the parent `find`
 *     keeps its open stream offset past the rewritten prefix, `loop` grows
 *     exponentially ahead of the reader at amortized O(1) bytes per VM tick
 *     without scanning `.`.
 *   * Because all instructions live in ROM files, the main `find` command is
 *     constant O(1) size (~211-229 KB, 314-324 outer `-exec` nodes, ~16-28 MB
 *     RSS) regardless of input EIR size, avoiding both `ARG_MAX` limits and
 *     linear `VmData` growth on `fork()`.
 *
 * - Base-16 (6x4-bit) file-size registers and O(log B) bit-decomposed writes:
 *   Each 24-bit architectural register `r` (`0..5`) is represented by six
 *   files `r<r>.0 .. r<r>.5` whose byte sizes hold 4-bit nibbles `0..15`
 *   (limb radix `B = 16`, plus temporary register `r6.0..r6.5` and limb-0
 *   scratch `r7.0`). Within one `find` invocation, multiple `-fprintf`
 *   clauses targeting the same path share one `FILE*` opened at parse time
 *   and append (summing their byte counts), whereas each `-fprintf` clause
 *   incurs a parse-time `openat()`. To map a visited file of byte size
 *   `v` (`0..B-1`) to an output byte count in O(log B) rather than O(B)
 *   clauses, `gf_emit_size_bit_decomp` emits one
 *   `-fprintf FILE '%<2^b * scale>.0f'` clause per output bit `b` (with
 *   positional weight `scale`) gated by minimal contiguous `-size` intervals
 *   (at most 4 `-fprintf` clauses per nibble).
 *
 * - O(1)-fork carry-lookahead/carry-select arithmetic and ternary compare:
 *   * Operand roles inside `-files0-from` scratch lists (`t.op` for inputs,
 *     `t.res` for result limbs) are tagged by leading
 *     slash count (`./`, `.//`, `.///`, ...) and matched via `-path`
 *     patterns `.<k+1 slashes>[!/]*`, binding all limbs in one `find`
 *     without directory traversal; `td` stores the destination register ID
 *     (`0..5`) in its byte size.
 *   * `ADD`, `SUB`, `CMP`, and `JCMP` share Step 1, writing nibble sums into
 *     scratch files `s0..s5` (`s_i = a_i + b_i` for `ADD`; ones'-complement
 *     nibble sums `a_i + (15 - b_i)` for `SUB`/`CMP`/`JCMP`, with the empty
 *     seed file `k` prepended to `t.op` on `SUB` to add `+1` to `s0` for
 *     24-bit two's-complement subtraction).
 *   * For `ADD`/`SUB`, Step 2 writes `r7.0 = s0 % 16`, precomputes both
 *     carry-in limbs `q<i>.0 = s_i % 16` and `q<i>.1 = (s_i + 1) % 16` for
 *     `i` in `1..5` (carry-select), and writes a 5-trit
 *     kill/propagate/generate filename `g<d0..d4>` (`0`/`1`/`2`) to scratch
 *     list `t.gp`, referencing 243 pre-created empty files
 *     `g00000..g22222`. Step 3 resolves all 5 carries in parallel via
 *     `-name` globs on `t.gp` (carry-lookahead) and writes `t.res`
 *     (selected limbs) so `GF_M_COMMIT_BASE + r` commits all 6 limbs and
 *     sets `; = GF_M_PC_FMT` in one `find`.
 *   * For `CMP`/`JCMP`, the lower 3 nibbles (`s0..s2` vs. 15, via `t.gpl`)
 *     fold into a 1-trit scratch file `cl` (byte size `0..2`), combine with
 *     `s3..s5` (`2`/`1`/`0` for `< 15`, `== 15`, `> 15`) into
 *     `g<cl><d3><d4><d5>0` in `t.gp`, and evaluate any of the 6 unsigned
 *     24-bit relations in 1 (`EQ`/`NE`) or 4 (`LT`/`GT`/`LE`/`GE`) `-name`
 *     globs. `MOV dst, imm` has 6 direct register arms (`GF_VM_MOV_IMM_BASE`)
 *     that copy `r6.0..r6.5` into `r<dst>.0..r<dst>.5` in one fork.
 *
 * - O(1)-fork nibble-bucketed (4 + 4 + 16)-bit memory:
 *   * A 24-bit word address is split into six 4-bit nibble files `a.0..a.5`,
 *     from lowest nibble `a.0` to highest `a.5`. `a.0` selects one of 16
 *     bucket files `m0..mf`; `a.1` selects one of 16 marker files `u0..uf`,
 *     where `c.u1` caches the single index `x` whose `u<x>` has byte size `1`
 *     while all other `u` files have size `0`; and `hi16 = a.2..a.5` is the
 *     16-bit page number.
 *   * Each stored 24-bit word occupies 6 NUL-separated 73-char entries in
 *     `m<a.0>` of the form
 *     `./<3-chars-per-bit(a.2:4, a.3:4, a.4:4, a.5:4, limb:3, val:4)>u<a.1>`,
 *     encoding bit `0` as `.//` and bit `1` as `/./` for `limb` in `0..5` and
 *     `val` in `0..15`, followed by the trailer `e\0hc\0` (end marker `e` and
 *     page-class file `hc` of byte size `0..4`). Because `.//` and `/./`
 *     resolve to `.`, every entry resolves as a POSIX relative path to
 *     `./u<a.1>`. One `find -files0-from m<a.0>` can therefore filter entries
 *     with `a.1 == c.u1` via `stat()` (`-size 1c` on `LOAD`, `-empty` on
 *     `STORE`) and dispatch the `hc`-selected decode/filter state at the
 *     trailer.
 *   * `GF_M_LOAD_PREP`, `GF_M_STORE_PREP`, and `GF_M_MEM_DISPATCH` (for
 *     `LOAD`, `STORE`, and post-`u`-marker-update retry) build a
 *     4-entry route list `t.gp`:
 *     `eq.<c.u1:4><a.1:4>\0p.<class>\0./m.op\0.//a.0\0`. This references 256
 *     4-bit equality files `eq.*`, 135 coarsened page-class files `p.*` over
 *     `{0,f,x}^3 x {0,1,e,f,x}`, and operation flag `m.op` (size `0` for
 *     `LOAD`, `1` for `STORE`). In one `find`, `gf_emit_mem_route` verifies
 *     `c.u1 == a.1` (routing misses to `GF_M_UNMARK_U`), writes `hc`, and
 *     dispatches `GF_M_LOAD_BKT_BASE + a.0` or
 *     `GF_M_STORE_READ_BKT_BASE + a.0`. On a `u`-cache hit, a hot-page `LOAD`
 *     takes 8 forks and a hot-page `STORE` takes 9 forks including instruction
 *     fetch (+4 forks when `a.1` changes).
 *   * Four hot 256-word pages (`hi16` in `{0x0000, 0x0001, 0xffff, 0xfffe}`,
 *     covering `0x000000..0x0001ff` for `.data` and `0xfffe00..0xffffff` for
 *     the top 512 stack words, with `hc` sizes `0..3`) use fixed-prefix `-path`
 *     matching with zero inner `fork+exec` calls and no `v`-marker updates.
 *     General 24-bit pages (`hc` size `4`) route through `GF_M_CHECK_V`,
 *     deleting `v<k>.<a.k>` (`k` in `2..5`, cached in `c.v2..c.v5` and reset
 *     via `GF_M_UNMARK_V2..5`) so `! -exec find v<k>.<x> -quit {}` matches
 *     the active upper nibbles.
 *   * `STORE` stages the 24-bit value in six nibble files `w.0..w.5` and
 *     shares one nibble-to-slash encoder across them; `GF_M_LOAD_PREP` and
 *     `GF_M_STORE_PREP` are separated so `LOAD` never opens `w.0..w.5`.
 *
 * - 8cc self-hosting:
 *   The C implementation stays within 8cc's 24-bit unsigned-`int` subset
 *   with bounded heap usage so self-hosted `elc` (`make elc-gnufind`) emits
 *   byte-for-byte identical scripts.
 *
 * ============================================================================
 * 3. Acknowledgements
 * ============================================================================
 *
 * The algorithmic optimizations and implementation in this backend were
 * developed with Gemini 4 Neon and Gemini 4 Carbon.
 */

#include <assert.h>
#include <ir/ir.h>
#include <stdlib.h>
#include <string.h>
#include <target/util.h>

#define GF_EXEC "-exec find "
#define GF_EXEC_END "\\; "
#define GF_EXEC_END_INNER "{} "

#define GF_SEMI "\\;"
#define GF_DOT_SLASH_SEMI "./" GF_SEMI
#define GF_LOOP "loop"
#define GF_EOF "e"
#define GF_SEP "s"
#define GF_SEED "k"
#define GF_INPUT "input"

#define GF_REG_COUNT 6
#define GF_REG_TMP_ID 6
#define GF_LIMBS 6 // 6 x 4-bit = 24-bit words (base-16)

#define GF_LOOP_BATCH 64

// Dispatch file (`;`) byte-size map (O(1) shared outer `-exec` nodes):
#define GF_M_ADD 1
#define GF_M_SUB 2
#define GF_M_CMP_EQ 3
#define GF_M_CMP_NE 4
#define GF_M_CMP_LT 5
#define GF_M_CMP_GT 6
#define GF_M_CMP_LE 7
#define GF_M_CMP_GE 8
#define GF_M_JCMP_EQ 9
#define GF_M_JCMP_NE 10
#define GF_M_JCMP_LT 11
#define GF_M_JCMP_GT 12
#define GF_M_JCMP_LE 13
#define GF_M_JCMP_GE 14
#define GF_M_JCMPR_EQ 15
#define GF_M_JCMPR_NE 16
#define GF_M_JCMPR_LT 17
#define GF_M_JCMPR_GT 18
#define GF_M_JCMPR_LE 19
#define GF_M_JCMPR_GE 20
#define GF_M_COMMIT_BASE 21      // 21..26 (6 regs, full 6-limb commit)
#define GF_M_LOAD_PREP 27
#define GF_M_STORE_PREP 28
#define GF_M_MEM_DISPATCH 29
#define GF_M_LOAD_DEC_0000 30
#define GF_M_LOAD_DEC_0001 31
#define GF_M_LOAD_DEC_FFFF 32
#define GF_M_LOAD_DEC_FFFE 33
#define GF_M_LOAD_DEC_GEN 34
#define GF_M_STORE_FILT_0000 35
#define GF_M_STORE_FILT_0001 36
#define GF_M_STORE_FILT_FFFF 37
#define GF_M_STORE_FILT_FFFE 38
#define GF_M_STORE_FILT_GEN 39
#define GF_M_UNMARK_U 40
#define GF_M_MARK_U_BASE 41                                     // 41..56 (16)
#define GF_M_LOAD_BKT_BASE (GF_M_MARK_U_BASE + 16)              // 57..72 (16)
#define GF_M_STORE_READ_BKT_BASE (GF_M_LOAD_BKT_BASE + 16)      // 73..88 (16)
#define GF_M_STORE_WRITE_BKT_BASE (GF_M_STORE_READ_BKT_BASE + 16) // 89..104
#define GF_M_PUTC (GF_M_STORE_WRITE_BKT_BASE + 16)              // 105
#define GF_M_CHECK_V (GF_M_PUTC + 1)                            // 106
#define GF_M_UNMARK_V2 (GF_M_CHECK_V + 1)                       // 107
#define GF_M_UNMARK_V3 (GF_M_UNMARK_V2 + 1)                     // 108
#define GF_M_UNMARK_V4 (GF_M_UNMARK_V3 + 1)                     // 109
#define GF_M_UNMARK_V5 (GF_M_UNMARK_V4 + 1)                     // 110
#define GF_M_MARK_V2_BASE (GF_M_UNMARK_V5 + 1)                  // 111..126 (16)
#define GF_M_MARK_V3_BASE (GF_M_MARK_V2_BASE + 16)              // 127..142 (16)
#define GF_M_MARK_V4_BASE (GF_M_MARK_V3_BASE + 16)              // 143..158 (16)
#define GF_M_MARK_V5_BASE (GF_M_MARK_V4_BASE + 16)              // 159..174 (16)
#define GF_M_PC_FMT (GF_M_MARK_V5_BASE + 16)                    // 175
#define GF_M_PC_CARRY (GF_M_PC_FMT + 1)                         // 176
#define GF_M_FETCH (GF_M_PC_CARRY + 1)                          // 177
#define GF_M_JMP_REG_FMT (GF_M_FETCH + 1)                       // 178
#define GF_M_JMP_REG_LOAD (GF_M_JMP_REG_FMT + 1)                // 179
#define GF_M_JMP_REG_J0 (GF_M_JMP_REG_LOAD + 1)                 // 180
#define GF_M_VM_BASE (GF_M_JMP_REG_J0 + 1)                      // 181..238 (58)

// Stored-program VM opcodes (0..57, stored directly in ROM `oa.<hex>`):
#define GF_VM_EXIT 0
#define GF_VM_MOV_IMM_BASE 1 // 1..6 (direct 1-fork MOV dst, imm for r0..r5)
#define GF_VM_MOV_REG 7
#define GF_VM_ADD_IMM 8
#define GF_VM_ADD_REG 9
#define GF_VM_SUB_IMM 10
#define GF_VM_SUB_REG 11
#define GF_VM_LOAD_IMM 12
#define GF_VM_LOAD_REG 13
#define GF_VM_STORE_IMM 14
#define GF_VM_STORE_REG 15
#define GF_VM_PUTC_IMM 16
#define GF_VM_PUTC_REG 17
#define GF_VM_GETC 18
#define GF_VM_JMP_IMM 19
#define GF_VM_JMP_REG 20
#define GF_VM_CMP_IMM_BASE 21   // 21..26 (EQ..GE)
#define GF_VM_CMP_REG_BASE 27   // 27..32 (EQ..GE)
#define GF_VM_JCMP_IMM_BASE 33  // 33..38 (EQ..GE, src=IMM, jmp=IMM)
#define GF_VM_JCMP_REG_BASE 39  // 39..44 (EQ..GE, src=REG, jmp=IMM)
#define GF_VM_JCMPR_IMM_BASE 45 // 45..50 (EQ..GE, src=IMM, jmp=REG)
#define GF_VM_JCMPR_REG_BASE 51 // 51..56 (EQ..GE, src=REG, jmp=REG)
#define GF_VM_NOP 57            // self-move (MOV r, r)
#define GF_VM_OP_COUNT 58

#define GF_MAX_PC 1048575 // 20-bit PC (p0..p4)

static const char *gf_reg_limb(int r, int limb) {
  static const char *const k_names[7][6] = {
      {"r0.0", "r0.1", "r0.2", "r0.3", "r0.4", "r0.5"},
      {"r1.0", "r1.1", "r1.2", "r1.3", "r1.4", "r1.5"},
      {"r2.0", "r2.1", "r2.2", "r2.3", "r2.4", "r2.5"},
      {"r3.0", "r3.1", "r3.2", "r3.3", "r3.4", "r3.5"},
      {"r4.0", "r4.1", "r4.2", "r4.3", "r4.4", "r4.5"},
      {"r5.0", "r5.1", "r5.2", "r5.3", "r5.4", "r5.5"},
      {"r6.0", "r6.1", "r6.2", "r6.3", "r6.4", "r6.5"},
  };
  assert(r >= 0 && r <= GF_REG_TMP_ID);
  assert(limb >= 0 && limb < GF_LIMBS);
  return k_names[r][limb];
}

static const char *gf_size_fmt(int n) {
  static char bufs[8][24];
  static int slot = 0;
  assert(n >= 0);
  if (n == 0) {
    return "";
  }
  char *b = bufs[slot];
  slot = (slot + 1) & 7;
  snprintf(b, 24, "%%%d.0f", n);
  return b;
}

// Fixed-width 3-chars-per-bit slash encoding: bit 0 -> ".//", bit 1 -> "/./".
static const char *gf_bits_as_path(int val, int nbits, bool with_leading_dot) {
  static char bufs[8][160];
  static int slot = 0;
  char *buf = bufs[slot];
  slot = (slot + 1) & 7;
  int p = 0;
  if (with_leading_dot) {
    buf[p++] = '.';
    buf[p++] = '/';
  }
  for (int step = 0; step < nbits; step++) {
    int i = nbits - 1 - step;
    if ((val >> i) & 1) {
      buf[p++] = '/';
      buf[p++] = '.';
      buf[p++] = '/';
    } else {
      buf[p++] = '.';
      buf[p++] = '/';
      buf[p++] = '/';
    }
  }
  buf[p] = 0;
  assert(p < 160);
  return buf;
}

// 50-char slash-encoded 16-bit upper page prefix `./<a2:4><a3:4><a4:4><a5:4>`.
static const char *gf_hi16_path(int a2, int a3, int a4, int a5) {
  static char bufs[4][64];
  static int slot = 0;
  char *buf = bufs[slot];
  slot = (slot + 1) & 3;
  const char *p2 = gf_bits_as_path(a2, 4, true);
  const char *p3 = gf_bits_as_path(a3, 4, false);
  const char *p4 = gf_bits_as_path(a4, 4, false);
  const char *p5 = gf_bits_as_path(a5, 4, false);
  snprintf(buf, 64, "%s%s%s%s", p2, p3, p4, p5);
  return buf;
}

static const char *gf_qmarks(int n) {
  static const char k_qmarks[] =
      "???????????????????????????????????????????????????????????????????????????????";
  assert(n >= 0 && n < 80);
  return k_qmarks + (79 - n);
}

static const char *gf_slash_tag_pattern(int k) {
  static char bufs[4][40];
  static int slot = 0;
  char *buf = bufs[slot];
  slot = (slot + 1) & 3;
  int p = 0;
  buf[p++] = '.';
  for (int i = 0; i <= k; i++) {
    buf[p++] = '/';
  }
  buf[p++] = '[';
  buf[p++] = '!';
  buf[p++] = '/';
  buf[p++] = ']';
  buf[p++] = '*';
  buf[p] = 0;
  return buf;
}

// O(log B) bit-decomposition -fprintf emitter (for input size v in 0..max_val,
// B = max_val + 1). Appends out = (mod > 0 ? (f(v) % mod) : f(v)) * scale +
// const_offset bytes, where f(v) = (invert_max > 0 ? (invert_max - v) : v) +
// add_before_mod. Uses unsigned-safe ascending loops for 24-bit 8cc.
static void gf_emit_size_bit_decomp(const char *dst_file, int max_val,
                                    int nbits, int mod, int add_before_mod,
                                    int invert_max, int scale, int const_offset,
                                    bool init_empty) {
  bool started = false;
  if (init_empty || const_offset > 0) {
    emit_str("-fprintf %s '%s' ", dst_file, gf_size_fmt(const_offset));
    started = true;
  }
  for (int step = 0; step < nbits; step++) {
    int b = nbits - 1 - step;
    int bit = 1 << b;
    bool any = false;
    int v = 0;
    while (v <= max_val) {
      int fv = (invert_max > 0 ? (invert_max - v) : v) + add_before_mod;
      int mv = (mod > 0) ? (fv % mod) : fv;
      if (mv & bit) {
        if (!any) {
          if (started) {
            emit_str(", ");
          }
          emit_str("\\( \\( ");
          any = true;
          started = true;
        } else {
          emit_str("-o ");
        }
        int s = v;
        while (v <= max_val) {
          int fv2 = (invert_max > 0 ? (invert_max - v) : v) + add_before_mod;
          int mv2 = (mod > 0) ? (fv2 % mod) : fv2;
          if (!(mv2 & bit)) {
            break;
          }
          v++;
        }
        int e = v - 1;
        if (s == e) {
          emit_str("-size %dc ", s);
        } else if (s == 0) {
          emit_str("-size -%dc ", e + 1);
        } else if (e == max_val) {
          emit_str("-size +%dc ", s - 1);
        } else {
          emit_str("-size +%dc -size -%dc ", s - 1, e + 1);
        }
      } else {
        v++;
      }
    }
    if (any) {
      emit_str("\\) -fprintf %s '%s' -o -true \\) ", dst_file,
               gf_size_fmt(bit * scale));
    }
  }
}

static void gf_emit_nibble_as_slash_bits(const char *dst_file,
                                         const char *prefix_str) {
  bool started = false;
  if (prefix_str && prefix_str[0]) {
    emit_str("-fprintf %s '%s' ", dst_file, prefix_str);
    started = true;
  }
  for (int step = 0; step < 4; step++) {
    int b = 3 - step;
    int bit = 1 << b;
    if (started) {
      emit_str(", ");
    }
    started = true;
    emit_str("\\( \\( ");
    bool first = true;
    int v = 0;
    while (v <= 15) {
      if (v & bit) {
        int s = v;
        while (v <= 15 && (v & bit)) {
          v++;
        }
        int e = v - 1;
        if (!first) {
          emit_str("-o ");
        }
        first = false;
        if (s == e) {
          emit_str("-size %dc ", s);
        } else if (s == 0) {
          emit_str("-size -%dc ", e + 1);
        } else if (e == 15) {
          emit_str("-size +%dc ", s - 1);
        } else {
          emit_str("-size +%dc -size -%dc ", s - 1, e + 1);
        }
      } else {
        v++;
      }
    }
  emit_str("\\) -fprintf %s '/./' -o -fprintf %s './/' \\) ", dst_file,
             dst_file);
  }
}

// Bit-decomposed 4-bit binary ASCII ('0'/'1') emitter (8 -fprintf clauses
// total, folding optional prefix into bit 3 and optional suffix into bit 0).
static void gf_emit_nibble_as_bin_bits(const char *dst_file,
                                       const char *prefix_str,
                                       const char *suffix_str) {
  for (int step = 0; step < 4; step++) {
    int b = 3 - step;
    int bit = 1 << b;
    if (step > 0) {
      emit_str(", ");
    }
    emit_str("\\( \\( ");
    bool first = true;
    int v = 0;
    while (v <= 15) {
      if (v & bit) {
        int s = v;
        while (v <= 15 && (v & bit)) {
          v++;
        }
        int e = v - 1;
        if (!first) {
          emit_str("-o ");
        }
        first = false;
        if (s == e) {
          emit_str("-size %dc ", s);
        } else if (s == 0) {
          emit_str("-size -%dc ", e + 1);
        } else if (e == 15) {
          emit_str("-size +%dc ", s - 1);
        } else {
          emit_str("-size +%dc -size -%dc ", s - 1, e + 1);
        }
      } else {
        v++;
      }
    }
    const char *pfx = (step == 0 && prefix_str) ? prefix_str : "";
    const char *sfx = (step == 3 && suffix_str) ? suffix_str : "";
    emit_str("\\) -fprintf %s '%s1%s' -o -fprintf %s '%s0%s' \\) ", dst_file,
             pfx, sfx, dst_file, pfx, sfx);
  }
}

static void gf_emit_eq_match_clauses() {
  for (int x = 0; x < 16; x++) {
    int b3 = (x >> 3) & 1, b2 = (x >> 2) & 1, b1 = (x >> 1) & 1, b0 = x & 1;
    emit_str("%s-name eq.%d%d%d%d%d%d%d%d ", x ? "-o " : "", b3, b2, b1, b0, b3,
             b2, b1, b0);
  }
}

static void gf_emit_page_nibble_class(int nib, const char *prefix_str,
                                      const char *suffix_str) {
  if (nib != 2) {
    emit_str("\\( -empty -fprintf t.gp '%s0%s' -o -size 15c -fprintf t.gp "
             "'%sf%s' -o -fprintf t.gp '%sx%s' \\) ",
             prefix_str, suffix_str, prefix_str, suffix_str, prefix_str,
             suffix_str);
  } else {
    emit_str("\\( -empty -fprintf t.gp '0%s' -o -size 1c -fprintf t.gp '1%s' ",
             suffix_str, suffix_str);
    emit_str("-o -size 14c -fprintf t.gp 'e%s' -o -size 15c -fprintf t.gp "
             "'f%s' -o -fprintf t.gp 'x%s' \\) ",
             suffix_str, suffix_str, suffix_str);
  }
}

typedef void (*gf_leaf_fn)(int val, void *ctx);

static void gf_emit_size_bst(int lo, int hi, gf_leaf_fn leaf_fn, void *ctx) {
  if (lo == hi) {
    leaf_fn(lo, ctx);
    return;
  }
  int mid = (lo + hi) / 2;
  emit_str("-size +%dc ", mid);
  if (mid + 1 == hi) {
    leaf_fn(hi, ctx);
  } else {
    emit_str("\\( ");
    gf_emit_size_bst(mid + 1, hi, leaf_fn, ctx);
    emit_str("\\) ");
  }
  emit_str("-o ");
  if (lo == mid) {
    leaf_fn(lo, ctx);
  } else {
    emit_str("\\( ");
    gf_emit_size_bst(lo, mid, leaf_fn, ctx);
    emit_str("\\) ");
  }
}

// --- Top-level bucket / marker leaves ---
typedef struct {
  int base;
  int v_nib;
} GfVLeafCtx;

static void gf_leaf_mark_v(int val, void *vctx) {
  GfVLeafCtx *ctx = (GfVLeafCtx *)vctx;
  int idx = val - ctx->base;
  emit_str(GF_EXEC "v%d.%x -delete " GF_EXEC_END, ctx->v_nib, idx);
  emit_str(GF_EXEC GF_SEED " -fprintf c.v%d '%s' -fprintf " GF_DOT_SLASH_SEMI
                           " '%s' " GF_EXEC_END,
           ctx->v_nib, gf_size_fmt(idx), gf_size_fmt(GF_M_CHECK_V));
}

static void gf_leaf_mark_u(int val, void *vctx) {
  (void)vctx;
  int idx = val - GF_M_MARK_U_BASE;
  emit_str(GF_EXEC GF_SEED " -fprintf u%x '1' -fprintf c.u1 '%s' -fprintf "
                           GF_DOT_SLASH_SEMI " '%s' " GF_EXEC_END,
           idx & 15, gf_size_fmt(idx & 15), gf_size_fmt(GF_M_MEM_DISPATCH));
}

static void gf_leaf_load_bkt(int val, void *vctx) {
  (void)vctx;
  int idx = val - GF_M_LOAD_BKT_BASE;
  emit_str(GF_EXEC "-files0-from m%x -path hc \\( ", idx & 15);
  emit_str("-empty -fprintf " GF_DOT_SLASH_SEMI " '%s' ",
           gf_size_fmt(GF_M_LOAD_DEC_0000));
  emit_str("-o -size 1c -fprintf " GF_DOT_SLASH_SEMI " '%s' ",
           gf_size_fmt(GF_M_LOAD_DEC_0001));
  emit_str("-o -size 2c -fprintf " GF_DOT_SLASH_SEMI " '%s' ",
           gf_size_fmt(GF_M_LOAD_DEC_FFFF));
  emit_str("-o -size 3c -fprintf " GF_DOT_SLASH_SEMI " '%s' ",
           gf_size_fmt(GF_M_LOAD_DEC_FFFE));
  emit_str("-o -fprintf " GF_DOT_SLASH_SEMI " '%s' \\) ",
           gf_size_fmt(GF_M_LOAD_DEC_GEN));
  emit_str("-o -path " GF_EOF " -fprintf t.1 'td\\0' "
           "-o -size 1c -fprint0 t.1 " GF_EXEC_END);
}

static void gf_leaf_store_bkt_read(int val, void *vctx) {
  (void)vctx;
  int idx = val - GF_M_STORE_READ_BKT_BASE;
  emit_str(GF_EXEC "-files0-from m%x -path hc \\( ", idx & 15);
  emit_str("-empty -fprintf " GF_DOT_SLASH_SEMI " '%s' ",
           gf_size_fmt(GF_M_STORE_FILT_0000));
  emit_str("-o -size 1c -fprintf " GF_DOT_SLASH_SEMI " '%s' ",
           gf_size_fmt(GF_M_STORE_FILT_0001));
  emit_str("-o -size 2c -fprintf " GF_DOT_SLASH_SEMI " '%s' ",
           gf_size_fmt(GF_M_STORE_FILT_FFFF));
  emit_str("-o -size 3c -fprintf " GF_DOT_SLASH_SEMI " '%s' ",
           gf_size_fmt(GF_M_STORE_FILT_FFFE));
  emit_str("-o -fprintf " GF_DOT_SLASH_SEMI " '%s' \\) ",
           gf_size_fmt(GF_M_STORE_FILT_GEN));
  emit_str("-o -fprint0 t.0 " GF_EXEC_END);
}

static void gf_leaf_store_bkt_write(int val, void *vctx) {
  (void)vctx;
  int idx = val - GF_M_STORE_WRITE_BKT_BASE;
  emit_str(GF_EXEC "-files0-from t.2 \\( -path hc -fprintf " GF_DOT_SLASH_SEMI
                   " '%s' -o -true \\) , -fprint0 m%x " GF_EXEC_END,
           gf_size_fmt(GF_M_PC_FMT), idx & 15);
}

static void gf_leaf_putc(int val, void *vctx) {
  (void)vctx;
  emit_str("-printf '\\%d%d%d' ", (val >> 6) & 7, (val >> 3) & 7, val & 7);
}

// --- Shared delegate arm emitters ---

static void gf_emit_arith_cmp_step1(const char *exec_end) {
  emit_str(GF_EXEC "-files0-from t.op ");
  emit_str("-path " GF_SEED " -fprintf s0 '1' ");
  for (int step = 0; step < GF_LIMBS; step++) {
    int i = GF_LIMBS - 1 - step;
    const char *sf = format("s%d", i);
    emit_str("-o -path '%s' \\( ", gf_slash_tag_pattern(2 * i + 1));
    gf_emit_size_bit_decomp(sf, 15, 4, 0, 0, 15, 1, 0, false);
    emit_str("\\) -o -path '%s' \\( ", gf_slash_tag_pattern(2 * i));
    gf_emit_size_bit_decomp(sf, 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) ");
  }
  emit_str("%s", exec_end);
}

static void gf_emit_add_sub_finish(const char *exec_end) {
  emit_str(GF_EXEC "s0 s1 s2 s3 s4 s5 td ");
  emit_str("-name s0 \\( \\( -size +15c -fprintf t.gp 'g2' -o -fprintf t.gp "
           "'g0' \\) , \\( ");
  gf_emit_size_bit_decomp("r7.0", 31, 4, 16, 0, 0, 1, 0, false);
  emit_str("\\) \\) ");
  for (int i = 1; i <= 4; i++) {
    emit_str("-o -name s%d \\( \\( -size +15c -fprintf t.gp '2' -o -size 15c "
             "-fprintf t.gp '1' -o -fprintf t.gp '0' \\) , \\( ",
             i);
    gf_emit_size_bit_decomp(format("q%d.0", i), 30, 4, 16, 0, 0, 1, 0, false);
    emit_str("\\) , \\( ");
    gf_emit_size_bit_decomp(format("q%d.1", i), 30, 4, 16, 1, 0, 1, 0, false);
    emit_str("\\) \\) ");
  }
  emit_str("-o -name s5 \\( \\( ");
  gf_emit_size_bit_decomp("q5.0", 30, 4, 16, 0, 0, 1, 0, false);
  emit_str("\\) , \\( ");
  gf_emit_size_bit_decomp("q5.1", 30, 4, 16, 1, 0, 1, 0, false);
  emit_str("\\) \\) ");
  emit_str("-o -name td \\( ");
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, GF_REG_COUNT - 1, 3, 0, 0, 0, 1,
                          GF_M_COMMIT_BASE, true);
  emit_str("\\) %s", exec_end);

  emit_str(GF_EXEC "-files0-from t.gp ");
  emit_str("-fprintf t.res './r7.0\\0' ");
  emit_str(", \\( -name 'g2*' -fprintf t.res './/q1.1\\0' -o -fprintf t.res "
           "'.//q1.0\\0' \\) ");
  emit_str(", \\( \\( -name 'g?2*' -o -name 'g21*' \\) -fprintf t.res "
           "'.///q2.1\\0' -o -fprintf t.res './//q2.0\\0' \\) ");
  emit_str(", \\( \\( -name 'g?""?2*' -o -name 'g?21*' -o -name 'g211*' \\) "
           "-fprintf t.res './///q3.1\\0' -o -fprintf t.res './///q3.0\\0' "
           "\\) ");
  emit_str(", \\( \\( -name 'g?""?""?2*' -o -name 'g?""?21*' -o -name "
           "'g?211*' -o -name 'g2111*' \\) -fprintf t.res './////q4.1\\0' -o "
           "-fprintf t.res './////q4.0\\0' \\) ");
  emit_str(", \\( \\( -name 'g?""?""?""?2' -o -name 'g?""?""?21' -o -name "
           "'g?""?211' -o -name 'g?2111' -o -name 'g21111' \\) -fprintf t.res "
           "'.//////q5.1\\0' -o -fprintf t.res './/////q5.0\\0' \\) %s",
           exec_end);
}

static void gf_emit_gp4_cond(Op op) {
  switch (op) {
  case EQ:
    emit_str("-name g11110 ");
    break;
  case NE:
    emit_str("! -name g11110 ");
    break;
  case LT:
    emit_str("\\( -name 'g?""?""?20' -o -name 'g?""?210' -o -name 'g?2110' -o "
             "-name 'g21110' \\) ");
    break;
  case GE:
    emit_str("! \\( -name 'g?""?""?20' -o -name 'g?""?210' -o -name 'g?2110' "
             "-o -name 'g21110' \\) ");
    break;
  case GT:
    emit_str("\\( -name 'g?""?""?00' -o -name 'g?""?010' -o -name 'g?0110' -o "
             "-name 'g01110' \\) ");
    break;
  case LE:
    emit_str("! \\( -name 'g?""?""?00' -o -name 'g?""?010' -o -name 'g?0110' "
             "-o -name 'g01110' \\) ");
    break;
  default:
    error("oops (gp4_cond)");
  }
}

static void gf_emit_cmp_jcmp_finish(const char *exec_end) {
  emit_str(GF_EXEC "s0 s1 s2 ");
  emit_str("-name s0 \\( -size -15c -fprintf t.gpl 'g2' -o -size 15c -fprintf "
           "t.gpl 'g1' -o -fprintf t.gpl 'g0' \\) -o ");
  emit_str("-name s1 \\( -size -15c -fprintf t.gpl '2' -o -size 15c -fprintf "
           "t.gpl '1' -o -fprintf t.gpl '0' \\) -o ");
  emit_str("-name s2 \\( -size -15c -fprintf t.gpl '200' -o -size 15c -fprintf "
           "t.gpl '100' -o -fprintf t.gpl '000' \\) %s",
           exec_end);

  emit_str(GF_EXEC "-files0-from t.gpl ");
  emit_str("-name g11100 -fprintf cl '1' -o ");
  emit_str("\\( -name 'g?""?200' -o -name 'g?2100' -o -name 'g21100' \\) "
           "-fprintf cl '11' -o ");
  emit_str("-fprintf cl '' %s", exec_end);

  emit_str(GF_EXEC "cl s3 s4 s5 ");
  emit_str("-name cl \\( -size 2c -fprintf t.gp 'g2' -o -size 1c -fprintf t.gp "
           "'g1' -o -fprintf t.gp 'g0' \\) -o ");
  emit_str("-name s3 \\( -size -15c -fprintf t.gp '2' -o -size 15c -fprintf "
           "t.gp '1' -o -fprintf t.gp '0' \\) -o ");
  emit_str("-name s4 \\( -size -15c -fprintf t.gp '2' -o -size 15c -fprintf "
           "t.gp '1' -o -fprintf t.gp '0' \\) -o ");
  emit_str("-name s5 \\( -size -15c -fprintf t.gp '20' -o -size 15c -fprintf "
           "t.gp '10' -o -fprintf t.gp '00' \\) %s",
           exec_end);

  static const Op ops[6] = {EQ, NE, LT, GT, LE, GE};

  emit_str("\\( -size -%dc \\( ", GF_M_JCMP_EQ);
  for (int i = 0; i < 6; i++) {
    if (i) {
      emit_str("-o ");
    }
    emit_str("-size %dc " GF_EXEC "-files0-from t.gp ", GF_M_CMP_EQ + i);
    gf_emit_gp4_cond(ops[i]);
    emit_str("-fprintf r7.0 '1' -o -fprintf r7.0 '' %s", exec_end);
  }
  emit_str("\\) " GF_EXEC
           "td -fprintf t.res './r7.0\\0.//e\\0.///e\\0.////e\\0./////e\\0.//////e\\0' ");
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, GF_REG_COUNT - 1, 3, 0, 0, 0, 1,
                          GF_M_COMMIT_BASE, true);
  emit_str("%s\\) -o -size -%dc \\( ", exec_end, GF_M_JCMPR_EQ);

  for (int i = 0; i < 6; i++) {
    if (i) {
      emit_str("-o ");
    }
    emit_str("-size %dc " GF_EXEC "-files0-from t.gp ", GF_M_JCMP_EQ + i);
    gf_emit_gp4_cond(ops[i]);
    emit_str("-fprintf " GF_DOT_SLASH_SEMI " '%s' -o -fprintf " GF_DOT_SLASH_SEMI
             " '%s' %s",
             gf_size_fmt(GF_M_VM_BASE + GF_VM_JMP_IMM),
             gf_size_fmt(GF_M_PC_FMT), exec_end);
  }
  emit_str("\\) -o \\( ");
  for (int i = 0; i < 6; i++) {
    if (i) {
      emit_str("-o ");
    }
    emit_str("-size %dc " GF_EXEC "-files0-from t.gp ", GF_M_JCMPR_EQ + i);
    gf_emit_gp4_cond(ops[i]);
    emit_str("-fprintf " GF_DOT_SLASH_SEMI " '%s' -o -fprintf " GF_DOT_SLASH_SEMI
             " '%s' %s",
             gf_size_fmt(GF_M_JMP_REG_J0), gf_size_fmt(GF_M_PC_FMT), exec_end);
  }
  emit_str("\\) ");
}

// Unified 6-limb register commit and return to GF_M_PC_FMT in a single `find`.
static void gf_emit_commit_and_pc(int r, const char *exec_end) {
  emit_str(GF_EXEC "-files0-from t.res ");
  for (int step = 0; step < GF_LIMBS; step++) {
    int i = GF_LIMBS - 1 - step;
    if (step > 0) {
      emit_str("-o ");
    }
    emit_str("-path '%s' \\( ", gf_slash_tag_pattern(i));
    if (i == 0) {
      emit_str("-fprintf " GF_DOT_SLASH_SEMI " '%s' , ",
               gf_size_fmt(GF_M_PC_FMT));
    }
    gf_emit_size_bit_decomp(gf_reg_limb(r, i), 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) ");
  }
  emit_str("%s", exec_end);
}

// --- (4 + 4 + 16)-bit memory machine (16 buckets m0..mf, 16 u0..uf, 4 hot pages) ---
// Fastpath pages (0 inner forks, 0 v-cache misses):
//   hc = 0: hi16 == 0x0000 (0x000000..0x0000ff, lower 256 .data words)
//   hc = 1: hi16 == 0x0001 (0x000100..0x0001ff, next  256 .data words)
//   hc = 2: hi16 == 0xffff (0xffff00..0xffffff, top   256 stack words)
//   hc = 3: hi16 == 0xfffe (0xfffe00..0xfffeff, next  256 stack words)
//   hc = 4: general 24-bit hi16 via v2..v5 lazy absence-marker cache

static void gf_emit_mem_route(const char *exec_end) {
  // Direct 1-fork route over t.gp = eq.<c.u1:4><a.1:4>\0p.<c5..c2>\0./m.op\0.//a.0\0
  // - u-cache miss exits immediately via -quit to GF_M_UNMARK_U;
  // - 4 hot pages (0x0000, 0x0001, 0xffff, 0xfffe) set hc and fall through to
  //   ./m.op and .//a.0 to set ./\; = GF_M_{LOAD,STORE_READ}_BKT_BASE + a.0;
  // - general 24-bit pages set hc = '1111' and exit via -quit to GF_M_CHECK_V.
  emit_str(GF_EXEC "-files0-from t.gp ");
  emit_str("-path './m.op' \\( -empty -fprintf " GF_DOT_SLASH_SEMI
           " '%s' -o -fprintf " GF_DOT_SLASH_SEMI " '%s' \\) -o ",
           gf_size_fmt(GF_M_LOAD_BKT_BASE),
           gf_size_fmt(GF_M_STORE_READ_BKT_BASE));
  emit_str("-path './/a.0' \\( ");
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) -o -name 'eq.*' \\( \\( ");
  gf_emit_eq_match_clauses();
  emit_str("\\) -o -fprintf " GF_DOT_SLASH_SEMI " '%s' -quit \\) -o ",
           gf_size_fmt(GF_M_UNMARK_U));
  emit_str("-name p.0000 -fprintf hc '' -o ");
  emit_str("-name p.0001 -fprintf hc '1' -o ");
  emit_str("-name p.ffff -fprintf hc '11' -o ");
  emit_str("-name p.fffe -fprintf hc '111' -o ");
  emit_str("-fprintf hc '1111' -fprintf " GF_DOT_SLASH_SEMI " '%s' -quit %s",
           gf_size_fmt(GF_M_CHECK_V), exec_end);
}

static void gf_emit_prep_addr_and_tgp_clauses() {
  static const int tag_nib[5] = {1, 5, 4, 3, 2};
  // Tag 0: ./c.u1 -> writes 'eq.<4bits>' to t.gp
  emit_str("-path '%s' \\( ", gf_slash_tag_pattern(0));
  gf_emit_nibble_as_bin_bits("t.gp", "eq.", "");
  emit_str("\\) -o ");
  // Tags 1..5: .//r.1, .///r.5, .////r.4, ./////r.3, .//////r.2
  for (int ti = 0; ti < 5; ti++) {
    int nib = tag_nib[ti];
    emit_str("-path '%s' \\( \\( ", gf_slash_tag_pattern(ti + 1));
    gf_emit_size_bit_decomp(format("a.%d", nib), 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) , ");
    if (nib == 1) {
      gf_emit_nibble_as_bin_bits("t.gp", "", "\\0");
    } else if (nib == 5) {
      gf_emit_page_nibble_class(5, "p.", "");
    } else if (nib == 2) {
      gf_emit_page_nibble_class(2, "", "\\0./m.op\\0.//a.0\\0");
    } else {
      gf_emit_page_nibble_class(nib, "", "");
    }
    emit_str("\\) -o ");
  }
  // Tag 6: .///////r.0 -> writes a.0
  emit_str("-path '%s' \\( ", gf_slash_tag_pattern(6));
  gf_emit_size_bit_decomp("a.0", 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) ");
}

static void gf_emit_mem_prep_and_dispatch_unified(const char *exec_end) {
  emit_str("\\( -size %dc ", GF_M_MEM_DISPATCH);
  emit_str(GF_EXEC "c.u1 a.1 a.5 a.4 a.3 a.2 ");
  emit_str("-name c.u1 \\( ");
  gf_emit_nibble_as_bin_bits("t.gp", "eq.", "");
  emit_str("\\) -o -name a.1 \\( ");
  gf_emit_nibble_as_bin_bits("t.gp", "", "\\0");
  emit_str("\\) -o -name a.5 ");
  gf_emit_page_nibble_class(5, "p.", "");
  emit_str("-o -name a.4 ");
  gf_emit_page_nibble_class(4, "", "");
  emit_str("-o -name a.3 ");
  gf_emit_page_nibble_class(3, "", "");
  emit_str("-o -name a.2 ");
  gf_emit_page_nibble_class(2, "", "\\0./m.op\\0.//a.0\\0");
  emit_str("%s-o -size %dc ", exec_end, GF_M_LOAD_PREP);

  // LOAD_PREP (addr + t.gp directly in 1 fork; does not touch w.0..w.5)
  emit_str(GF_EXEC "-files0-from t.op ");
  gf_emit_prep_addr_and_tgp_clauses();
  emit_str("%s-o ", exec_end);

  // STORE_PREP (w.0..w.5 + addr + t.gp directly in 1 fork)
  emit_str(GF_EXEC "-files0-from t.op ");
  for (int step = 0; step < GF_LIMBS; step++) {
    int i = GF_LIMBS - 1 - step;
    emit_str("-path '%s' \\( ", gf_slash_tag_pattern(7 + i));
    gf_emit_size_bit_decomp(format("w.%d", i), 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) -o ");
  }
  gf_emit_prep_addr_and_tgp_clauses();
  emit_str("%s\\) ", exec_end);

  gf_emit_mem_route(exec_end);
}

// Cold general 24-bit v2..v5 lazy absence-marker check & bucket dispatch:
static void gf_emit_check_v_impl(const char *exec_end) {
  static const char *v_pfxs[4] = {"./eq.", ".//eq.", ".///eq.", ".////eq."};
  static const int unmark_vs[4] = {GF_M_UNMARK_V2, GF_M_UNMARK_V3,
                                   GF_M_UNMARK_V4, GF_M_UNMARK_V5};
  emit_str(GF_EXEC "c.v2 a.2 c.v3 a.3 c.v4 a.4 c.v5 a.5 ");
  for (int vi = 0; vi < 4; vi++) {
    int nib = vi + 2;
    if (vi > 0) {
      emit_str("-o ");
    }
    emit_str("-name c.v%d \\( ", nib);
    gf_emit_nibble_as_bin_bits("t.gp", v_pfxs[vi], "");
    emit_str("\\) -o -name a.%d \\( ", nib);
    gf_emit_nibble_as_bin_bits(
        "t.gp", "", (vi == 3) ? "\\0./////m.op\\0.//////a.0\\0" : "\\0");
    emit_str("\\) ");
  }
  emit_str("%s", exec_end);

  emit_str(GF_EXEC "-files0-from t.gp ");
  emit_str("-path '%s' \\( -empty -fprintf " GF_DOT_SLASH_SEMI
           " '%s' -o -fprintf " GF_DOT_SLASH_SEMI " '%s' \\) -o ",
           gf_slash_tag_pattern(4), gf_size_fmt(GF_M_LOAD_BKT_BASE),
           gf_size_fmt(GF_M_STORE_READ_BKT_BASE));
  emit_str("-path '%s' \\( ", gf_slash_tag_pattern(5));
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) ");
  for (int vi = 0; vi < 4; vi++) {
    emit_str("-o -path '%s' \\( \\( ", gf_slash_tag_pattern(vi));
    gf_emit_eq_match_clauses();
    emit_str("\\) -o -fprintf " GF_DOT_SLASH_SEMI " '%s' -quit \\) ",
             gf_size_fmt(unmark_vs[vi]));
  }
  emit_str("%s", exec_end);
}

static void gf_emit_hi_matches_predicate() {
  emit_str("\\( ");
  for (int x = 0; x < 16; x++) {
    if (x) {
      emit_str("-o ");
    }
    emit_str("-path '%s*' ! " GF_EXEC "v2.%x -quit " GF_EXEC_END_INNER,
             gf_bits_as_path(x, 4, true), x);
  }
  emit_str("\\) ");
  for (int nib = 3; nib <= 5; nib++) {
    int skip = 14 + (nib - 3) * 12;
    const char *qm = gf_qmarks(skip);
    emit_str("\\( ");
    for (int x = 0; x < 16; x++) {
      if (x) {
        emit_str("-o ");
      }
      emit_str("-path '%s%s*' ! " GF_EXEC "v%d.%x -quit " GF_EXEC_END_INNER, qm,
               gf_bits_as_path(x, 4, false), nib, x);
    }
    emit_str("\\) ");
  }
}

// Decode 6 limbs and dispatch `./\; = COMMIT_BASE + td` in one `find`.
static void gf_emit_load_decode_from(const char *src_file,
                                     const char *hi_prefix,
                                     const char *exec_end) {
  static const char *limb_dsts[6] = {"r7.0", "q1.0", "q2.0",
                                     "q3.0", "q4.0", "q5.0"};
  emit_str(GF_EXEC "-files0-from %s -path td \\( ", src_file);
  emit_str("-fprintf t.res "
           "'./r7.0\\0.//q1.0\\0.///q2.0\\0.////q3.0\\0./////q4.0\\0.//////q5.0\\0' , ");
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, GF_REG_COUNT - 1, 3, 0, 0, 0, 1,
                          GF_M_COMMIT_BASE, true);
  emit_str("\\) ");
  for (int l = 0; l < GF_LIMBS; l++) {
    const char *lbits = gf_bits_as_path(l, 3, false);
    emit_str("-o -path '%s%s*' \\( ", hi_prefix, lbits);
    for (int step = 0; step < 4; step++) {
      int b = 3 - step;
      if (step > 0) {
        emit_str(", ");
      }
      int skip_val = (3 - b) * 3;
      emit_str("\\( -path '%s%s%s/./*' -fprintf %s '%s' -o -true \\) ",
               hi_prefix, lbits, gf_qmarks(skip_val), limb_dsts[l],
               gf_size_fmt(1 << b));
    }
    emit_str("\\) ");
  }
  emit_str("%s", exec_end);
}

static const char *gf_fast_hi16_prefix(int mode) {
  switch (mode) {
  case 0:
    return gf_hi16_path(0, 0, 0, 0);
  case 1:
    return gf_hi16_path(1, 0, 0, 0);
  case 2:
    return gf_hi16_path(15, 15, 15, 15);
  case 3:
    return gf_hi16_path(14, 15, 15, 15);
  default:
    return NULL;
  }
}

// STORE filter + materialize + route to STORE_WRITE_BKT_BASE + a.0 in 2 forks.
// mode: 0..3 -> 0-fork fastpaths (0x0000, 0x0001, 0xffff, 0xfffe); 4 -> gen.
static void gf_emit_store_filt_and_build(int mode, const char *exec_end) {
  const char *hi_fixed = gf_fast_hi16_prefix(mode);

  // 1) Filter t.0 -> t.1 (ending with `e\0./a.0\0`)
  emit_str(GF_EXEC "-files0-from t.0 ");
  emit_str("-path " GF_EOF " -fprintf t.1 '");
  for (int l = 0; l < GF_LIMBS; l++) {
    if (mode == 4) {
      emit_str("a.2\\0a.3\\0a.4\\0a.5\\0w.%d\\0a.1\\0", l);
    } else {
      emit_str("w.%d\\0a.1\\0", l);
    }
  }
  emit_str(GF_EOF "\\0./a.0\\0' -o -empty -fprint0 t.1 -o ");
  if (mode != 4) {
    emit_str("! -path '%s*' -fprint0 t.1 %s", hi_fixed, exec_end);
  } else {
    emit_str("! \\( ");
    gf_emit_hi_matches_predicate();
    emit_str("\\) -fprint0 t.1 %s", exec_end);
  }

  // 2) Materialize t.2 (ending with `e\0hc\0`) and route `./\;` via `./a.0`.
  emit_str(GF_EXEC "-files0-from t.1 ");
  emit_str("-path './a.0' \\( ");
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, 15, 4, 0, 0, 0, 1,
                          GF_M_STORE_WRITE_BKT_BASE, true);
  emit_str("\\) -o -path " GF_EOF " -fprintf t.2 '" GF_EOF "\\0hc\\0' -o \\( ");
  if (mode == 4) {
    emit_str("-name a.2 -fprintf t.2 './' -o -name a.3 -o -name a.4 -o -name "
             "a.5 -o ");
  }
  for (int l = 0; l < GF_LIMBS; l++) {
    if (l) {
      emit_str("-o ");
    }
    if (mode != 4) {
      emit_str("-name w.%d -fprintf t.2 '%s%s' ", l, hi_fixed,
               gf_bits_as_path(l, 3, false));
    } else {
      emit_str("-name w.%d -fprintf t.2 '%s' ", l, gf_bits_as_path(l, 3, false));
    }
  }
  emit_str("\\) \\( ");
  gf_emit_nibble_as_slash_bits("t.2", "");
  emit_str("\\) -o -name a.1 \\( ");
  for (int x = 0; x < 16; x++) {
    if (x) {
      emit_str("-o ");
    }
    emit_str("-size %dc -fprintf t.2 'u%x\\0' ", x, x);
  }
  emit_str("\\) -o -fprint0 t.2 %s", exec_end);
}

static void gf_emit_putc_impl() {
  emit_str(GF_EXEC "-files0-from t.op ");
  emit_str("-path '%s' \\( ", gf_slash_tag_pattern(1));
  gf_emit_size_bit_decomp("s0", 15, 4, 0, 0, 0, 16, 0, false);
  emit_str("\\) -o -path '%s' \\( ", gf_slash_tag_pattern(0));
  gf_emit_size_bit_decomp("s0", 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) " GF_EXEC_END);

  emit_str(GF_EXEC "s0 -fprintf " GF_DOT_SLASH_SEMI " '%s' , \\( ",
           gf_size_fmt(GF_M_PC_FMT));
  gf_emit_size_bst(0, 255, gf_leaf_putc, NULL);
  emit_str("\\) " GF_EXEC_END);
}

// --- Stored-program VM helpers & emitters ---

static const char *gf_slash_dots(int tag) {
  static const char *const k_dots[18] = {
      "./",
      ".//",
      ".///",
      ".////",
      "./////",
      ".//////",
      ".///////",
      ".////////",
      "./////////",
      ".//////////",
      ".///////////",
      ".////////////",
      "./////////////",
      ".//////////////",
      ".///////////////",
      ".////////////////",
      "./////////////////",
      ".//////////////////",
  };
  assert(tag >= 0 && tag < 18);
  return k_dots[tag];
}

static void gf_emit_mem_t_op_addr(int addr_r) {
  static const int tag_nib[6] = {1, 5, 4, 3, 2, 0};
  emit_str("./c.u1\\0");
  for (int ti = 0; ti < 6; ti++) {
    emit_str("%s%s\\0", gf_slash_dots(ti + 1),
             gf_reg_limb(addr_r, tag_nib[ti]));
  }
}

static void gf_emit_mem_t_op_val(int val_r) {
  for (int i = 0; i < GF_LIMBS; i++) {
    emit_str("%s%s\\0", gf_slash_dots(7 + i), gf_reg_limb(val_r, i));
  }
}

static void gf_emit_pc_fmt_impl(bool pc20) {
  static const char *const k_pfxs[13] = {
      "oa.",    "\\0od.", "\\0i0.", "\\0i1.", "\\0i2.", "\\0i3.", "\\0i4.",
      "\\0i5.", "\\0k0.", "\\0k1.", "\\0k2.", "\\0k3.", "\\0k4."};
  int nfiles = pc20 ? 13 : 12;
  const char *end_dots = gf_slash_dots(nfiles);

  emit_str(GF_EXEC "-files0-from p.list ");
  emit_str("-path '%sk' -fprintf pc.f '\\0q0\\0' ", end_dots);
  emit_str("-o -path '%sp0' \\( -size 15c -fprintf q0 '' -fprintf "
           GF_DOT_SLASH_SEMI " '%s' -o \\( -fprintf " GF_DOT_SLASH_SEMI
           " '%s' , \\( ",
           end_dots, gf_size_fmt(GF_M_PC_CARRY), gf_size_fmt(GF_M_FETCH));
  gf_emit_size_bit_decomp("q0", 14, 4, 0, 1, 0, 1, 0, false);
  emit_str("\\) \\) \\) ");
  emit_str("-o -name 'p*' \\( ");
  for (int x = 0; x < 16; x++) {
    if (x) {
      emit_str("-o ");
    }
    emit_str("-size %dc -fprintf pc.f '%x' ", x, x);
  }
  emit_str("\\) ");
  for (int fi = 0; fi < nfiles; fi++) {
    emit_str("-o -path '%sk' -fprintf pc.f '%s' ", gf_slash_dots(fi),
             k_pfxs[fi]);
  }
  emit_str(GF_EXEC_END);
}

static void gf_emit_pc_carry_impl(bool pc20) {
  emit_str(GF_EXEC "p1 p2 p3 %s", pc20 ? "p4 " : "");
  emit_str("-name p1 \\( \\( -size 15c -fprintf t.gp 'g1' -o -fprintf t.gp "
           "'g0' \\) , \\( ");
  gf_emit_size_bit_decomp("q1.1", 15, 4, 16, 1, 0, 1, 0, false);
  emit_str("\\) \\) -o -name p2 \\( \\( -size 15c -fprintf t.gp '1' -o "
           "-fprintf t.gp '0' \\) , \\( ");
  gf_emit_size_bit_decomp("q2.0", 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) , \\( ");
  gf_emit_size_bit_decomp("q2.1", 15, 4, 16, 1, 0, 1, 0, false);
  emit_str("\\) \\) ");
  if (!pc20) {
    emit_str("-o -name p3 \\( -fprintf t.gp '000' , \\( ");
    gf_emit_size_bit_decomp("q3.0", 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) , \\( ");
    gf_emit_size_bit_decomp("q3.1", 15, 4, 16, 1, 0, 1, 0, false);
    emit_str("\\) \\) " GF_EXEC_END);
  } else {
    emit_str("-o -name p3 \\( \\( -size 15c -fprintf t.gp '1' -o -fprintf "
             "t.gp '0' \\) , \\( ");
    gf_emit_size_bit_decomp("q3.0", 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) , \\( ");
    gf_emit_size_bit_decomp("q3.1", 15, 4, 16, 1, 0, 1, 0, false);
    emit_str("\\) \\) -o -name p4 \\( -fprintf t.gp '00' , \\( ");
    gf_emit_size_bit_decomp("q4.0", 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) , \\( ");
    gf_emit_size_bit_decomp("q4.1", 15, 4, 16, 1, 0, 1, 0, false);
    emit_str("\\) \\) " GF_EXEC_END);
  }

  emit_str(GF_EXEC "-files0-from t.gp -fprintf t.res './q1.1\\0' ");
  emit_str(", \\( -name 'g1*' -fprintf t.res './/q2.1\\0' -o -fprintf t.res "
           "'.//q2.0\\0' \\) ");
  emit_str(", \\( -name 'g11*' -fprintf t.res './//q3.1\\0' -o -fprintf t.res "
           "'.///q3.0\\0' \\) ");
  if (pc20) {
    emit_str(", \\( -name 'g111*' -fprintf t.res './///q4.1\\0' -o -fprintf "
             "t.res './///q4.0\\0' \\) ");
  }
  emit_str(GF_EXEC_END);

  emit_str(GF_EXEC "-files0-from t.res ");
  emit_str("-path '%s' \\( -fprintf " GF_DOT_SLASH_SEMI " '%s' , \\( ",
           gf_slash_tag_pattern(0), gf_size_fmt(GF_M_FETCH));
  gf_emit_size_bit_decomp("p1", 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) \\) -o -path '%s' \\( ", gf_slash_tag_pattern(1));
  gf_emit_size_bit_decomp("p2", 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) -o -path '%s' \\( ", gf_slash_tag_pattern(2));
  gf_emit_size_bit_decomp("p3", 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) ");
  if (pc20) {
    emit_str("-o -path '%s' \\( ", gf_slash_tag_pattern(3));
    gf_emit_size_bit_decomp("p4", 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) ");
  }
  emit_str(GF_EXEC_END);
}

static void gf_emit_fetch_impl(bool pc20) {
  emit_str(GF_EXEC "-files0-from pc.f ");
  emit_str("-name 'oa.*' \\( ");
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, GF_VM_OP_COUNT - 1, 6, 0, 0, 0, 1,
                          GF_M_VM_BASE, true);
  emit_str("\\) -o -name 'od.*' \\( ");
  gf_emit_size_bit_decomp("td", GF_REG_COUNT - 1, 3, 0, 0, 0, 1, 0, false);
  emit_str("\\) ");
  for (int i = 0; i < GF_LIMBS; i++) {
    emit_str("-o -name 'i%d.*' \\( ", i);
    gf_emit_size_bit_decomp(gf_reg_limb(GF_REG_TMP_ID, i), 15, 4, 0, 0, 0, 1, 0,
                            false);
    emit_str("\\) ");
  }
  int jn = pc20 ? 5 : 4;
  for (int i = 0; i < jn; i++) {
    emit_str("-o -name 'k%d.*' \\( ", i);
    gf_emit_size_bit_decomp(format("j%d", i), 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) ");
  }
  emit_str("-o -name q0 \\( ");
  gf_emit_size_bit_decomp("p0", 15, 4, 0, 0, 0, 1, 0, false);
  emit_str("\\) " GF_EXEC_END);
}

static void gf_emit_vm_arith_imm(bool is_add, bool with_cin, int target_m) {
  emit_str(GF_EXEC "td -fprintf " GF_DOT_SLASH_SEMI " '%s' , \\( ",
           gf_size_fmt(target_m));
  for (int d = 0; d < GF_REG_COUNT; d++) {
    if (d) {
      emit_str("-o ");
    }
    emit_str("-size %dc -fprintf t.op '", d);
    if (with_cin) {
      emit_str(GF_SEED "\\0");
    }
    for (int i = 0; i < GF_LIMBS; i++) {
      emit_str("%s%s\\0", gf_slash_dots(2 * i), gf_reg_limb(d, i));
      int stag = is_add ? (2 * i) : (2 * i + 1);
      emit_str("%s%s\\0", gf_slash_dots(stag), gf_reg_limb(GF_REG_TMP_ID, i));
    }
    emit_str("' ");
  }
  emit_str("\\) " GF_EXEC_END);
}

static void gf_emit_vm_arith_reg(bool is_add, bool with_cin, int target_m) {
  emit_str(GF_EXEC "td r6.0 -name td \\( -fprintf " GF_DOT_SLASH_SEMI
                   " '%s' , \\( ",
           gf_size_fmt(target_m));
  for (int d = 0; d < GF_REG_COUNT; d++) {
    if (d) {
      emit_str("-o ");
    }
    emit_str("-size %dc -fprintf t.op '", d);
    if (with_cin) {
      emit_str(GF_SEED "\\0");
    }
    for (int i = 0; i < GF_LIMBS; i++) {
      emit_str("%s%s\\0", gf_slash_dots(2 * i), gf_reg_limb(d, i));
    }
    emit_str("' ");
  }
  emit_str("\\) \\) -o -name r6.0 \\( ");
  for (int s = 0; s < GF_REG_COUNT; s++) {
    if (s) {
      emit_str("-o ");
    }
    emit_str("-size %dc -fprintf t.op '", s);
    for (int i = 0; i < GF_LIMBS; i++) {
      int stag = is_add ? (2 * i) : (2 * i + 1);
      emit_str("%s%s\\0", gf_slash_dots(stag), gf_reg_limb(s, i));
    }
    emit_str("' ");
  }
  emit_str("\\) " GF_EXEC_END);
}

static const char *gf_hex_str(int val, int ndig) {
  static const char k_hex[17] = "0123456789abcdef";
  static char buf[8];
  for (int step = 0; step < ndig; step++) {
    int d = ndig - 1 - step;
    buf[step] = k_hex[(val >> (4 * d)) & 15];
  }
  buf[ndig] = 0;
  return buf;
}

static void gf_emit_jmp_reg_select(const char *reg_id_file, bool pc20,
                                   bool j20) {
  int nfiles = pc20 ? 5 : 4;
  int ndig = j20 ? 5 : 4;
  const char *end_dots = gf_slash_dots(nfiles);
  emit_str(GF_EXEC "%s -fprintf " GF_DOT_SLASH_SEMI " '%s' , \\( ", reg_id_file,
           gf_size_fmt(GF_M_JMP_REG_FMT));
  for (int r = 0; r < GF_REG_COUNT; r++) {
    if (r) {
      emit_str("-o ");
    }
    emit_str("-size %dc -fprintf t.op '", r);
    // High-limb OOB check entries first so non-zero immediately quits to EXIT.
    emit_str("%s%s\\0", end_dots, gf_reg_limb(r, 5));
    if (!j20) {
      emit_str("%s%s\\0", end_dots, gf_reg_limb(r, 4));
    }
    for (int fi = 0; fi < nfiles; fi++) {
      const char *dots = gf_slash_dots(fi);
      emit_str("%sk\\0", dots);
      for (int step = 0; step < ndig; step++) {
        int d = ndig - 1 - step;
        emit_str("%s%s\\0", dots, gf_reg_limb(r, d));
      }
    }
    emit_str("%sk\\0' ", end_dots);
  }
  emit_str("\\) " GF_EXEC_END);
}

static void gf_emit_limb_cmp_const_trit(int thresh, const char *pfx) {
  if (thresh == 0) {
    emit_str("\\( -empty -fprintf t.gp '%s1' -o -fprintf t.gp '%s2' \\) ", pfx,
             pfx);
  } else if (thresh == 15) {
    emit_str("\\( -size 15c -fprintf t.gp '%s1' -o -fprintf t.gp '%s0' \\) ",
             pfx, pfx);
  } else {
    emit_str("\\( -size -%dc -fprintf t.gp '%s0' -o -size %dc -fprintf t.gp "
             "'%s1' -o -fprintf t.gp '%s2' \\) ",
             thresh, pfx, thresh, pfx, pfx);
  }
}

static void gf_emit_jmp_reg_fmt_impl(bool pc20, bool j20, int orig_oob_pc) {
  static const char *const k_pfxs[5] = {"ja.", "\\0jb.", "\\0jc.", "\\0jd.",
                                        "\\0je."};
  int nfiles = pc20 ? 5 : 4;
  int ndig = j20 ? 5 : 4;
  int j_lim = j20 ? (GF_MAX_PC + 1) : 65536;
  const char *end_dots = gf_slash_dots(nfiles);

  if (orig_oob_pc <= 0) {
    emit_str(GF_EXEC GF_SEED " -fprintf " GF_DOT_SLASH_SEMI " '%s' " GF_EXEC_END,
             gf_size_fmt(GF_M_VM_BASE + GF_VM_EXIT));
    return;
  }

  emit_str(GF_EXEC "-files0-from t.op ");
  emit_str("-path '%sk' -fprintf t.jf '\\0' ", end_dots);
  emit_str("-o -path '%s*' \\( -empty -o -fprintf t.gp 'g20000' -quit \\) ",
           end_dots);
  for (int fi = 0; fi < nfiles; fi++) {
    emit_str("-o -path '%sk' \\( -fprintf t.jf '%s' ", gf_slash_dots(fi),
             k_pfxs[fi]);
    if (fi == 0 && orig_oob_pc >= j_lim) {
      emit_str("-fprintf t.gp 'g00000' ");
    }
    emit_str("\\) ");
  }
  emit_str("-o \\( \\( ");
  for (int x = 0; x < 16; x++) {
    if (x) {
      emit_str("-o ");
    }
    emit_str("-size %dc -fprintf t.jf '%x' ", x, x);
  }
  emit_str("\\) ");
  if (orig_oob_pc < j_lim) {
    emit_str(", \\( -path '%s' \\( ", gf_slash_tag_pattern(0));
    for (int step = 0; step < ndig; step++) {
      int d = ndig - 1 - step;
      if (step > 0) {
        emit_str("-o ");
      }
      const char *pfx = (step == 0) ? (j20 ? "g" : "g1") : "";
      emit_str("-name '*.%d' ", d);
      gf_emit_limb_cmp_const_trit((orig_oob_pc >> (4 * d)) & 15, pfx);
    }
    emit_str("\\) -o -true \\) ");
  }
  emit_str("\\) " GF_EXEC_END);

  emit_str(GF_EXEC "-files0-from t.gp \\( -name 'g0*' -o -name 'g10*' -o -name "
                   "'g110*' -o -name 'g1110*' -o -name 'g11110' \\) -fprintf "
                   GF_DOT_SLASH_SEMI " '%s' -o -fprintf " GF_DOT_SLASH_SEMI
                   " '%s' " GF_EXEC_END,
           gf_size_fmt(GF_M_JMP_REG_LOAD),
           gf_size_fmt(GF_M_VM_BASE + GF_VM_EXIT));
}

static void gf_emit_jmp_reg_load_impl(bool pc20) {
  static const char *const k_names[5] = {"ja.*", "jb.*", "jc.*", "jd.*",
                                         "je.*"};
  int nfiles = pc20 ? 5 : 4;
  emit_str(GF_EXEC "-files0-from t.jf ");
  for (int i = 0; i < nfiles; i++) {
    if (i) {
      emit_str("-o ");
    }
    emit_str("-name '%s' \\( ", k_names[i]);
    if (i == 0) {
      emit_str("-fprintf " GF_DOT_SLASH_SEMI " '%s' , \\( ",
               gf_size_fmt(GF_M_PC_FMT));
      gf_emit_size_bit_decomp("p0", 15, 4, 0, 0, 0, 1, 0, false);
      emit_str("\\) ");
    } else {
      gf_emit_size_bit_decomp(format("p%d", i), 15, 4, 0, 0, 0, 1, 0, false);
    }
    emit_str("\\) ");
  }
  emit_str(GF_EXEC_END);
}

static void gf_emit_vm_getc_impl() {
  emit_str(GF_EXEC GF_SEED " -fprintf r6.0 '' -fprintf r6.1 '' -fprintf r6.2 "
                           "'' -fprintf r6.3 '' -fprintf r6.4 '' -fprintf r6.5 "
                           "'' -fprintf t.1 '' " GF_EXEC_END);
  emit_str("\\( " GF_EXEC "t.f -delete " GF_EXEC_END ", -true \\) ");
  emit_str(GF_EXEC "-files0-from " GF_INPUT " ");
  emit_str(GF_EXEC "t.f -quit " GF_EXEC_END_INNER "-fprintf t.1 '%%f\\0' -o ");
  emit_str(GF_EXEC "-quit -fprint t.f " GF_EXEC_END_INNER "\\( \\( ");
  for (int lo = 0; lo < 16; lo++) {
    if (lo) {
      emit_str("-o ");
    }
    emit_str("\\( ");
    for (int hi = 0; hi < 16; hi++) {
      if (hi) {
        emit_str("-o ");
      }
      emit_str("-name %d ", hi * 16 + lo);
    }
    emit_str("\\) -fprintf r6.0 '%s' ", gf_size_fmt(lo));
  }
  emit_str("\\) , \\( ");
  for (int hi = 0; hi < 16; hi++) {
    if (hi) {
      emit_str("-o ");
    }
    emit_str("\\( ");
    for (int lo = 0; lo < 16; lo++) {
      if (lo) {
        emit_str("-o ");
      }
      emit_str("-name %d ", hi * 16 + lo);
    }
    emit_str("\\) -fprintf r6.1 '%s' ", gf_size_fmt(hi));
  }
  emit_str("\\) \\) " GF_EXEC_END);
  emit_str(GF_EXEC "-files0-from t.1 -fprint0 " GF_INPUT " " GF_EXEC_END);
  emit_str(GF_EXEC "td -fprintf t.res "
                   "'./r6.0\\0.//r6.1\\0.///r6.2\\0.////r6.3\\0./////r6.4\\0.//////r6.5\\0' , \\( ");
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, GF_REG_COUNT - 1, 3, 0, 0, 0, 1,
                          GF_M_COMMIT_BASE, true);
  emit_str("\\) " GF_EXEC_END);
}

typedef struct {
  bool pc20;
  bool j20;
  bool has_getc;
  bool has_indirect_jmp;
} GfVmCtx;

static void gf_leaf_vm_op(int val, void *vctx) {
  GfVmCtx *ctx = (GfVmCtx *)vctx;
  int op = val - GF_M_VM_BASE;
  switch (op) {
  case GF_VM_EXIT:
    emit_str("-quit ");
    break;
  case GF_VM_NOP:
    emit_str(GF_EXEC GF_SEED " -fprintf " GF_DOT_SLASH_SEMI " '%s' " GF_EXEC_END,
             gf_size_fmt(GF_M_PC_FMT));
    break;
  case GF_VM_MOV_REG:
    emit_str(GF_EXEC "r6.0 td -name r6.0 \\( ");
    for (int s = 0; s < GF_REG_COUNT; s++) {
      if (s) {
        emit_str("-o ");
      }
      emit_str("-size %dc -fprintf t.res '", s);
      for (int i = 0; i < GF_LIMBS; i++) {
        emit_str("%s%s\\0", gf_slash_dots(i), gf_reg_limb(s, i));
      }
      emit_str("' ");
    }
    emit_str("\\) -o -name td \\( ");
    gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, GF_REG_COUNT - 1, 3, 0, 0, 0, 1,
                            GF_M_COMMIT_BASE, true);
    emit_str("\\) " GF_EXEC_END);
    break;
  case GF_VM_ADD_IMM:
    gf_emit_vm_arith_imm(true, false, GF_M_ADD);
    break;
  case GF_VM_ADD_REG:
    gf_emit_vm_arith_reg(true, false, GF_M_ADD);
    break;
  case GF_VM_SUB_IMM:
    gf_emit_vm_arith_imm(false, true, GF_M_SUB);
    break;
  case GF_VM_SUB_REG:
    gf_emit_vm_arith_reg(false, true, GF_M_SUB);
    break;
  case GF_VM_LOAD_IMM:
    emit_str(GF_EXEC GF_SEED " -fprintf t.op '");
    gf_emit_mem_t_op_addr(GF_REG_TMP_ID);
    emit_str("' -fprintf m.op '' -fprintf " GF_DOT_SLASH_SEMI " '%s' "
             GF_EXEC_END,
             gf_size_fmt(GF_M_LOAD_PREP));
    break;
  case GF_VM_LOAD_REG:
    emit_str(GF_EXEC "r6.0 -fprintf m.op '' -fprintf " GF_DOT_SLASH_SEMI
                     " '%s' , \\( ",
             gf_size_fmt(GF_M_LOAD_PREP));
    for (int s = 0; s < GF_REG_COUNT; s++) {
      if (s) {
        emit_str("-o ");
      }
      emit_str("-size %dc -fprintf t.op '", s);
      gf_emit_mem_t_op_addr(s);
      emit_str("' ");
    }
    emit_str("\\) " GF_EXEC_END);
    break;
  case GF_VM_STORE_IMM:
    emit_str(GF_EXEC "td -fprintf m.op '1' -fprintf " GF_DOT_SLASH_SEMI
                     " '%s' , -fprintf t.op '",
             gf_size_fmt(GF_M_STORE_PREP));
    gf_emit_mem_t_op_addr(GF_REG_TMP_ID);
    emit_str("' , \\( ");
    for (int d = 0; d < GF_REG_COUNT; d++) {
      if (d) {
        emit_str("-o ");
      }
      emit_str("-size %dc -fprintf t.op '", d);
      gf_emit_mem_t_op_val(d);
      emit_str("' ");
    }
    emit_str("\\) " GF_EXEC_END);
    break;
  case GF_VM_STORE_REG:
    emit_str(GF_EXEC "r6.0 td -name r6.0 \\( -fprintf m.op '1' -fprintf "
                     GF_DOT_SLASH_SEMI " '%s' , \\( ",
             gf_size_fmt(GF_M_STORE_PREP));
    for (int s = 0; s < GF_REG_COUNT; s++) {
      if (s) {
        emit_str("-o ");
      }
      emit_str("-size %dc -fprintf t.op '", s);
      gf_emit_mem_t_op_addr(s);
      emit_str("' ");
    }
    emit_str("\\) \\) -o -name td \\( ");
    for (int d = 0; d < GF_REG_COUNT; d++) {
      if (d) {
        emit_str("-o ");
      }
      emit_str("-size %dc -fprintf t.op '", d);
      gf_emit_mem_t_op_val(d);
      emit_str("' ");
    }
    emit_str("\\) " GF_EXEC_END);
    break;
  case GF_VM_PUTC_IMM:
    emit_str(GF_EXEC GF_SEED " -fprintf t.op './r6.0\\0.//r6.1\\0' -fprintf "
                             GF_DOT_SLASH_SEMI " '%s' " GF_EXEC_END,
             gf_size_fmt(GF_M_PUTC));
    break;
  case GF_VM_PUTC_REG:
    emit_str(GF_EXEC "td -fprintf " GF_DOT_SLASH_SEMI " '%s' , \\( ",
             gf_size_fmt(GF_M_PUTC));
    for (int d = 0; d < GF_REG_COUNT; d++) {
      if (d) {
        emit_str("-o ");
      }
      emit_str("-size %dc -fprintf t.op './%s\\0.//%s\\0' ", d,
               gf_reg_limb(d, 0), gf_reg_limb(d, 1));
    }
    emit_str("\\) " GF_EXEC_END);
    break;
  case GF_VM_GETC:
    if (ctx->has_getc) {
      gf_emit_vm_getc_impl();
    } else {
      emit_str("-quit ");
    }
    break;
  case GF_VM_JMP_IMM:
    emit_str(GF_EXEC "j0 j1 j2 j3 %s", ctx->pc20 ? "j4 " : "");
    emit_str("-name j0 \\( -fprintf " GF_DOT_SLASH_SEMI " '%s' , \\( ",
             gf_size_fmt(GF_M_PC_FMT));
    gf_emit_size_bit_decomp("p0", 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) \\) -o -name j1 \\( ");
    gf_emit_size_bit_decomp("p1", 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) -o -name j2 \\( ");
    gf_emit_size_bit_decomp("p2", 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) -o -name j3 \\( ");
    gf_emit_size_bit_decomp("p3", 15, 4, 0, 0, 0, 1, 0, false);
    emit_str("\\) ");
    if (ctx->pc20) {
      emit_str("-o -name j4 \\( ");
      gf_emit_size_bit_decomp("p4", 15, 4, 0, 0, 0, 1, 0, false);
      emit_str("\\) ");
    }
    emit_str(GF_EXEC_END);
    break;
  case GF_VM_JMP_REG:
    if (ctx->has_indirect_jmp) {
      gf_emit_jmp_reg_select("td", ctx->pc20, ctx->j20);
    } else {
      emit_str("-quit ");
    }
    break;
  default:
    if (op >= GF_VM_MOV_IMM_BASE && op < GF_VM_MOV_IMM_BASE + GF_REG_COUNT) {
      int r = op - GF_VM_MOV_IMM_BASE;
      emit_str(GF_EXEC "r6.0 r6.1 r6.2 r6.3 r6.4 r6.5 ");
      for (int i = 0; i < GF_LIMBS; i++) {
        if (i) {
          emit_str("-o ");
        }
        emit_str("-name r6.%d \\( ", i);
        if (i == 0) {
          emit_str("-fprintf " GF_DOT_SLASH_SEMI " '%s' , \\( ",
                   gf_size_fmt(GF_M_PC_FMT));
          gf_emit_size_bit_decomp(gf_reg_limb(r, 0), 15, 4, 0, 0, 0, 1, 0,
                                  false);
          emit_str("\\) ");
        } else {
          gf_emit_size_bit_decomp(gf_reg_limb(r, i), 15, 4, 0, 0, 0, 1, 0,
                                  false);
        }
        emit_str("\\) ");
      }
      emit_str(GF_EXEC_END);
    } else if (op >= GF_VM_CMP_IMM_BASE && op < GF_VM_CMP_IMM_BASE + 6) {
      gf_emit_vm_arith_imm(false, false,
                           GF_M_CMP_EQ + (op - GF_VM_CMP_IMM_BASE));
    } else if (op >= GF_VM_CMP_REG_BASE && op < GF_VM_CMP_REG_BASE + 6) {
      gf_emit_vm_arith_reg(false, false,
                           GF_M_CMP_EQ + (op - GF_VM_CMP_REG_BASE));
    } else if (op >= GF_VM_JCMP_IMM_BASE && op < GF_VM_JCMP_IMM_BASE + 6) {
      gf_emit_vm_arith_imm(false, false,
                           GF_M_JCMP_EQ + (op - GF_VM_JCMP_IMM_BASE));
    } else if (op >= GF_VM_JCMP_REG_BASE && op < GF_VM_JCMP_REG_BASE + 6) {
      gf_emit_vm_arith_reg(false, false,
                           GF_M_JCMP_EQ + (op - GF_VM_JCMP_REG_BASE));
    } else if (op >= GF_VM_JCMPR_IMM_BASE && op < GF_VM_JCMPR_IMM_BASE + 6) {
      gf_emit_vm_arith_imm(false, false,
                           GF_M_JCMPR_EQ + (op - GF_VM_JCMPR_IMM_BASE));
    } else if (op >= GF_VM_JCMPR_REG_BASE && op < GF_VM_JCMPR_REG_BASE + 6) {
      gf_emit_vm_arith_reg(false, false,
                           GF_M_JCMPR_EQ + (op - GF_VM_JCMPR_REG_BASE));
    } else {
      error("oops (vm_op)");
    }
    break;
  }
}

// --- Loop EOF handler ---
static void gf_emit_eof_handle() {
  emit_str("-path " GF_SEP " -printf '' -o ");
  emit_str("-path " GF_EOF " ");
  emit_str(GF_EXEC "-files0-from " GF_LOOP " -path " GF_EOF
                   " -fprintf t.lp '" GF_SEP "\\0" GF_EOF "\\0' -o -path " GF_SEP
                   " -fprintf t.lp '" GF_SEP "\\0" GF_SEP "\\0' " GF_EXEC_END);

  emit_str(GF_EXEC "-files0-from t.lp -fprintf " GF_LOOP " '");
  for (int i = 0; i < GF_LOOP_BATCH; i++) {
    emit_str(";\\0");
  }
  emit_str("%%f\\0' " GF_EXEC_END " -o ");
}

// --- Initialization ---
static void gf_init_state(bool has_getc, bool pc20) {
  emit_line("#!/bin/bash");
  emit_line("set -f # Disable globbing\n");

  emit_line("if [[ -z \"${GF_UNSAFE}\" ]]; then");
  emit_line("  if [[ -n \"${GF_TMPDIR}\" ]]; then");
  emit_line("    GF_PARENT=\"${GF_TMPDIR}\"");
  emit_line("  elif [[ -n \"${TMPDIR}\" ]]; then");
  emit_line("    GF_PARENT=\"${TMPDIR}\"");
  emit_line("  elif [[ -d /dev/shm && -w /dev/shm ]]; then");
  emit_line("    GF_PARENT=/dev/shm");
  emit_line("  else");
  emit_line("    GF_PARENT=/tmp");
  emit_line("  fi");
  emit_line("  DIR=$(mktemp -d \"${GF_PARENT}/gnufind_elvm.XXXXXXXXXX\")");
  emit_line("  if [[ ! -d \"$DIR\" ]]; then");
  emit_line("    exit 1");
  emit_line("  fi");
  emit_line("  cd \"$DIR\" || exit 1 # For safety");
  emit_line("  trap 'rm -rf \"$DIR\"' EXIT");
  emit_line("fi");

  emit_line("\n# Main program");

  emit_str("find . -maxdepth 0 -fprintf " GF_SEMI " '%s' ",
           gf_size_fmt(GF_M_PC_FMT));
  emit_str("-fprintf " GF_EOF " '' -fprintf " GF_SEP " '' -fprintf " GF_SEED
           " '' -fprintf " GF_LOOP " '" GF_EOF "\\0' ");
  emit_str("-fprintf c.u1 '' -fprintf c.v2 '' -fprintf c.v3 '' -fprintf c.v4 "
           "'' -fprintf c.v5 '' ");
  emit_str("-fprintf hc '' -fprintf m.op '' -fprintf td '' -fprintf cl '' ");
  emit_str("-fprintf p0 '' -fprintf p1 '' -fprintf p2 '' -fprintf p3 '' "
           "-fprintf p4 '' ");
  emit_str("-fprintf q0 '' -fprintf pc.f '' -fprintf t.jf '' ");
  emit_str("-fprintf j0 '' -fprintf j1 '' -fprintf j2 '' -fprintf j3 '' "
           "-fprintf j4 '' ");
  emit_str("-fprintf r7.0 '' -fprintf t.op '' -fprintf t.gp '' -fprintf t.gpl "
           "'' ");
  emit_str("-fprintf t.res '' -fprintf t.0 '' -fprintf t.1 '' "
           "-fprintf t.2 '' -fprintf t.lp '' ");
  for (int i = 0; i < GF_LIMBS; i++) {
    emit_str("-fprintf s%d '' -fprintf a.%d '' -fprintf w.%d '' ", i, i, i);
    if (i >= 1) {
      emit_str("-fprintf q%d.0 '' -fprintf q%d.1 '' ", i, i);
    }
  }
  for (int r = 0; r <= GF_REG_TMP_ID; r++) {
    for (int l = 0; l < GF_LIMBS; l++) {
      emit_str("-fprintf %s '' ", gf_reg_limb(r, l));
    }
  }
  for (int i = 1; i < 16; i++) {
    emit_str("-fprintf v2.%x '' -fprintf v3.%x '' -fprintf v4.%x '' -fprintf "
             "v5.%x '' ",
             i, i, i, i);
  }
  emit_str("-fprintf u0 '1' ");
  for (int i = 1; i < 16; i++) {
    emit_str("-fprintf u%x '' ", i);
  }
  // Static p.list for GF_M_PC_FMT
  emit_str("-fprintf p.list '");
  int nfiles = pc20 ? 13 : 12;
  int ndig = pc20 ? 5 : 4;
  for (int fi = 0; fi < nfiles; fi++) {
    const char *dots = gf_slash_dots(fi);
    emit_str("%sk\\0", dots);
    for (int step = 0; step < ndig; step++) {
      int d = ndig - 1 - step;
      emit_str("%sp%d\\0", dots, d);
    }
  }
  const char *end_dots = gf_slash_dots(nfiles);
  emit_str("%sk\\0%sp0\\0' ", end_dots, end_dots);
  emit_line("");

  for (int a = 0; a < 3; a++) {
    emit_str("find . -maxdepth 0 ");
    for (int b = 0; b < 3; b++) {
      for (int c = 0; c < 3; c++) {
        for (int d = 0; d < 3; d++) {
          for (int e = 0; e < 3; e++) {
            emit_str("-fprintf g%d%d%d%d%d '' ", a, b, c, d, e);
          }
        }
      }
    }
    emit_line("");
  }

  for (int half = 0; half < 2; half++) {
    emit_str("find . -maxdepth 0 ");
    for (int x = half * 8; x < (half + 1) * 8; x++) {
      for (int y = 0; y < 16; y++) {
        emit_str("-fprintf eq.%d%d%d%d%d%d%d%d '' ", (x >> 3) & 1, (x >> 2) & 1,
                 (x >> 1) & 1, x & 1, (y >> 3) & 1, (y >> 2) & 1, (y >> 1) & 1,
                 y & 1);
      }
    }
    emit_line("");
  }

  static const char p_hi_chars[3] = {'0', 'f', 'x'};
  static const char p_a2_chars[5] = {'0', '1', 'e', 'f', 'x'};
  emit_str("find . -maxdepth 0 ");
  for (int i5 = 0; i5 < 3; i5++) {
    for (int i4 = 0; i4 < 3; i4++) {
      for (int i3 = 0; i3 < 3; i3++) {
        for (int i2 = 0; i2 < 5; i2++) {
          emit_str("-fprintf p.%c%c%c%c '' ", p_hi_chars[i5], p_hi_chars[i4],
                   p_hi_chars[i3], p_a2_chars[i2]);
        }
      }
    }
  }
  emit_line("");

  if (has_getc) {
    emit_str("find . -maxdepth 0 -fprintf " GF_INPUT " '' ");
    for (int i = 0; i < 128; i++) {
      emit_str("-fprintf %d '' ", i);
    }
    emit_line("");
    emit_str("find . -maxdepth 0 ");
    for (int i = 128; i < 256; i++) {
      emit_str("-fprintf %d '' ", i);
    }
    emit_line("");
    emit_line("find -files0-from - -fprintf %s '%%f\\0'", GF_INPUT);
  }
}

static void gf_emit_mem_word_entries(int addr, int v) {
  int a1 = (addr >> 4) & 15;
  int a2 = (addr >> 8) & 15;
  int a3 = (addr >> 12) & 15;
  int a4 = (addr >> 16) & 15;
  int a5 = (addr >> 20) & 15;
  const char *hip = gf_hi16_path(a2, a3, a4, a5);
  for (int l = 0; l < GF_LIMBS; l++) {
    int vl = (v >> (4 * l)) & 15;
    emit_str("%s%su%x\\0", hip, gf_bits_as_path((l << 4) | vl, 7, false), a1);
  }
}

static void gf_init_mem_data(Data *data_head) {
  // Batch `.data` initialization so every individual `argv` string stays well
  // below Linux `MAX_ARG_STRLEN` (128 KB) and every `find` command stays well
  // below `ARG_MAX` (2 MB) and `RLIMIT_NOFILE` (< 256 open fds).
  int nz_total = 0;
  int bkt_cnt[16];
  for (int b = 0; b < 16; b++) {
    bkt_cnt[b] = 0;
  }
  int addr = 0;
  for (Data *data = data_head; data; data = data->next, addr++) {
    if ((data->v & 0xffffff) != 0) {
      nz_total++;
      bkt_cnt[addr & 15]++;
    }
  }
  if (nz_total <= 128) {
    emit_str("find . -maxdepth 0 ");
    addr = 0;
    for (Data *data = data_head; data; data = data->next, addr++) {
      int v = data->v & 0xffffff;
      if (v == 0) {
        continue;
      }
      emit_str("-fprintf m%x '", addr & 15);
      gf_emit_mem_word_entries(addr, v);
      emit_str("' ");
    }
    for (int b = 0; b < 16; b++) {
      emit_str("-fprintf m%x '" GF_EOF "\\0hc\\0' ", b);
    }
    emit_line("");
    return;
  }

  for (int b = 0; b < 16; b++) {
    if (bkt_cnt[b] == 0) {
      emit_line("find . -maxdepth 0 -fprintf m%x '" GF_EOF "\\0hc\\0'", b);
      continue;
    }
    // Up to 1024 words per `find` (~460 KB total argv), grouped into 64-word
    // `-fprintf` strings (~28.5 KB each, well under 128 KB MAX_ARG_STRLEN).
    int cmd_idx = 0;
    int words_in_cmd = 0;
    int words_in_arg = 0;
    int rem = bkt_cnt[b];
    addr = 0;
    for (Data *data = data_head; data; data = data->next, addr++) {
      if ((addr & 15) != b) {
        continue;
      }
      int v = data->v & 0xffffff;
      if (v == 0) {
        continue;
      }
      if (words_in_cmd == 0) {
        if (cmd_idx == 0) {
          emit_str("find . -maxdepth 0 ");
        } else {
          emit_line("find -O0 -files0-from m%x -fprint0 t.0", b);
          emit_str("find -O0 -files0-from t.0 -path " GF_EOF " ");
        }
      }
      if (words_in_arg == 0) {
        emit_str("-fprintf m%x '", b);
      }
      gf_emit_mem_word_entries(addr, v);
      words_in_arg++;
      words_in_cmd++;
      rem--;
      if (words_in_arg == 64 || words_in_cmd == 1024 || rem == 0) {
        if (rem == 0) {
          emit_str(GF_EOF "\\0hc\\0' ");
        } else if (words_in_cmd == 1024) {
          emit_str(GF_EOF "\\0' ");
        } else {
          emit_str("' ");
        }
        words_in_arg = 0;
      }
      if (words_in_cmd == 1024 || rem == 0) {
        if (cmd_idx > 0) {
          emit_str("-o -fprint0 m%x", b);
        }
        emit_line("");
        words_in_cmd = 0;
        cmd_idx++;
      }
    }
  }
}

static void gf_encode_inst(Inst *inst, const int *first_idx, int orig_oob_pc,
                           int num_insts, int *out_op, int *out_dst,
                           int *out_imm, int *out_jmp) {
  *out_op = GF_VM_EXIT;
  *out_dst = 0;
  *out_imm = 0;
  *out_jmp = 0;
  if (!inst) {
    return;
  }
  int imm_val = 0;
  if (inst->src.type == IMM) {
    imm_val = inst->src.imm & 0xffffff;
  } else {
    imm_val = inst->src.reg;
  }
  int jmp_val = 0;
  if (inst->jmp.type == IMM) {
    int t = inst->jmp.imm;
    jmp_val = ((unsigned int)t < (unsigned int)orig_oob_pc) ? first_idx[t]
                                                            : num_insts;
  } else {
    jmp_val = inst->jmp.reg;
  }
  switch (inst->op) {
  case MOV:
    if (inst->src.type == IMM) {
      *out_op = GF_VM_MOV_IMM_BASE + inst->dst.reg;
    } else if (inst->dst.reg == inst->src.reg) {
      *out_op = GF_VM_NOP;
    } else {
      *out_op = GF_VM_MOV_REG;
    }
    *out_dst = inst->dst.reg;
    *out_imm = imm_val;
    break;
  case ADD:
    *out_op = (inst->src.type == IMM) ? GF_VM_ADD_IMM : GF_VM_ADD_REG;
    *out_dst = inst->dst.reg;
    *out_imm = imm_val;
    break;
  case SUB:
    *out_op = (inst->src.type == IMM) ? GF_VM_SUB_IMM : GF_VM_SUB_REG;
    *out_dst = inst->dst.reg;
    *out_imm = imm_val;
    break;
  case LOAD:
    *out_op = (inst->src.type == IMM) ? GF_VM_LOAD_IMM : GF_VM_LOAD_REG;
    *out_dst = inst->dst.reg;
    *out_imm = imm_val;
    break;
  case STORE:
    *out_op = (inst->src.type == IMM) ? GF_VM_STORE_IMM : GF_VM_STORE_REG;
    *out_dst = inst->dst.reg;
    *out_imm = imm_val;
    break;
  case PUTC:
    if (inst->src.type == IMM) {
      *out_op = GF_VM_PUTC_IMM;
      *out_imm = inst->src.imm & 255;
    } else {
      *out_op = GF_VM_PUTC_REG;
      *out_dst = inst->src.reg;
    }
    break;
  case GETC:
    *out_op = GF_VM_GETC;
    *out_dst = inst->dst.reg;
    break;
  case EXIT:
    *out_op = GF_VM_EXIT;
    break;
  case JMP:
    if (inst->jmp.type == IMM) {
      *out_op = GF_VM_JMP_IMM;
      *out_jmp = jmp_val;
    } else {
      *out_op = GF_VM_JMP_REG;
      *out_dst = inst->jmp.reg;
    }
    break;
  case EQ:
  case NE:
  case LT:
  case GT:
  case LE:
  case GE:
    *out_op = ((inst->src.type == IMM) ? GF_VM_CMP_IMM_BASE
                                       : GF_VM_CMP_REG_BASE) +
              (inst->op - EQ);
    *out_dst = inst->dst.reg;
    *out_imm = imm_val;
    break;
  case JEQ:
  case JNE:
  case JLT:
  case JGT:
  case JLE:
  case JGE:
    if (inst->jmp.type == IMM) {
      *out_op = ((inst->src.type == IMM) ? GF_VM_JCMP_IMM_BASE
                                         : GF_VM_JCMP_REG_BASE) +
                (inst->op - JEQ);
    } else {
      *out_op = ((inst->src.type == IMM) ? GF_VM_JCMPR_IMM_BASE
                                         : GF_VM_JCMPR_REG_BASE) +
                (inst->op - JEQ);
    }
    *out_dst = inst->dst.reg;
    *out_imm = imm_val;
    *out_jmp = jmp_val;
    break;
  default:
    error("oops (encode_inst)");
  }
}

static void gf_init_rom(Inst **insts, int num_insts, const int *first_idx,
                        int orig_oob_pc, bool pc20, bool j20,
                        bool has_indirect_jmp) {
  int ndig = pc20 ? 5 : 4;
  int jn = pc20 ? 5 : 4;
  int batch = 0;
  for (int i = 0; i <= num_insts; i++) {
    if (batch == 0) {
      emit_str("find . -maxdepth 0 ");
    }
    int op = 0, dst = 0, imm = 0, jmp = 0;
    gf_encode_inst((i < num_insts) ? insts[i] : NULL, first_idx, orig_oob_pc,
                   num_insts, &op, &dst, &imm, &jmp);
    const char *hex = gf_hex_str(i, ndig);
    emit_str("-fprintf oa.%s '%s' ", hex, gf_size_fmt(op));
    emit_str("-fprintf od.%s '%s' ", hex, gf_size_fmt(dst));
    for (int l = 0; l < GF_LIMBS; l++) {
      emit_str("-fprintf i%d.%s '%s' ", l, hex,
               gf_size_fmt((imm >> (4 * l)) & 15));
    }
    for (int l = 0; l < jn; l++) {
      emit_str("-fprintf k%d.%s '%s' ", l, hex,
               gf_size_fmt((jmp >> (4 * l)) & 15));
    }
    batch++;
    if (batch >= 16 || i == num_insts) {
      emit_line("");
      batch = 0;
    }
  }
  if (has_indirect_jmp) {
    static const char *const k_jpfx[5] = {"ja", "jb", "jc", "jd", "je"};
    int jdig = j20 ? 5 : 4;
    batch = 0;
    for (int p = 0; p < orig_oob_pc; p++) {
      if (batch == 0) {
        emit_str("find . -maxdepth 0 ");
      }
      int idx = first_idx[p];
      const char *hex = gf_hex_str(p, jdig);
      for (int l = 0; l < jn; l++) {
        emit_str("-fprintf %s.%s '%s' ", k_jpfx[l], hex,
                 gf_size_fmt((idx >> (4 * l)) & 15));
      }
      batch++;
      if (batch >= 32 || p == orig_oob_pc - 1) {
        emit_line("");
        batch = 0;
      }
    }
  }
}

void target_gnufind(Module *module) {
  int orig_oob_pc = 0;
  int num_insts = 0;
  bool has_getc = false;
  bool has_indirect_jmp = false;
  for (Inst *inst = module->text; inst; inst = inst->next) {
    if (inst->pc + 1 > orig_oob_pc) {
      orig_oob_pc = inst->pc + 1;
    }
    if (inst->op == DUMP) {
      continue;
    }
    num_insts++;
    if (inst->op == GETC) {
      has_getc = true;
    }
    if ((inst->op == JMP || (inst->op >= JEQ && inst->op <= JGE)) &&
        inst->jmp.type == REG) {
      has_indirect_jmp = true;
    }
  }
  assert(num_insts < GF_MAX_PC);
  assert(orig_oob_pc <= GF_MAX_PC + 1);

  Inst **insts = (Inst **)malloc((num_insts + 1) * sizeof(Inst *));
  int *first_idx = (int *)malloc((orig_oob_pc + 1) * sizeof(int));
  for (int p = 0; p <= orig_oob_pc; p++) {
    first_idx[p] = num_insts;
  }
  int k = 0;
  for (Inst *inst = module->text; inst; inst = inst->next) {
    if (inst->op == DUMP) {
      continue;
    }
    if (first_idx[inst->pc] == num_insts) {
      first_idx[inst->pc] = k;
    }
    insts[k++] = inst;
  }
  for (int step = 0; step < orig_oob_pc; step++) {
    int p = orig_oob_pc - 1 - step;
    if (first_idx[p] == num_insts && p + 1 <= orig_oob_pc) {
      first_idx[p] = first_idx[p + 1];
    }
  }

  bool pc20 = (num_insts >= 65536);
  bool j20 = (orig_oob_pc > 65536);

  gf_init_state(has_getc, pc20);
  gf_init_mem_data(module->data);
  gf_init_rom(insts, num_insts, first_idx, orig_oob_pc, pc20, j20,
              has_indirect_jmp);
  free(insts);
  free(first_idx);

  emit_str("find -O0 -files0-from " GF_LOOP " ");
  gf_emit_eof_handle();
  emit_str("\\\n");

  emit_str("-path " GF_SEMI " \\( ");

  // 1) Stored-program VM instruction fetch & dispatch (GF_M_PC_FMT .. GF_M_VM_BASE+57)
  emit_str("-size +%dc \\( ", GF_M_PC_FMT - 1);
  emit_str("-size %dc \\( ", GF_M_PC_FMT);
  gf_emit_pc_fmt_impl(pc20);
  emit_str("\\) -o -size %dc \\( ", GF_M_FETCH);
  gf_emit_fetch_impl(pc20);
  emit_str("\\) -o -size +%dc \\( ", GF_M_VM_BASE - 1);
  GfVmCtx vm_ctx = {pc20, j20, has_getc, has_indirect_jmp};
  gf_emit_size_bst(GF_M_VM_BASE, GF_M_VM_BASE + GF_VM_OP_COUNT - 1,
                   gf_leaf_vm_op, &vm_ctx);
  emit_str("\\) -o -size %dc \\( ", GF_M_PC_CARRY);
  gf_emit_pc_carry_impl(pc20);
  if (has_indirect_jmp) {
    emit_str("\\) -o -size %dc \\( ", GF_M_JMP_REG_FMT);
    gf_emit_jmp_reg_fmt_impl(pc20, j20, orig_oob_pc);
    emit_str("\\) -o -size %dc \\( ", GF_M_JMP_REG_LOAD);
    gf_emit_jmp_reg_load_impl(pc20);
    emit_str("\\) -o -size %dc \\( ", GF_M_JMP_REG_J0);
    gf_emit_jmp_reg_select("j0", pc20, j20);
  }
  emit_str("\\) \\) -o \\\n");

  // 2) COMMIT_0..5 (GF_M_COMMIT_BASE .. +5)
  emit_str("-size +%dc -size -%dc \\( ", GF_M_COMMIT_BASE - 1,
           GF_M_COMMIT_BASE + GF_REG_COUNT);
  for (int r = 0; r < GF_REG_COUNT; r++) {
    if (r) {
      emit_str("-o ");
    }
    emit_str("-size %dc ", GF_M_COMMIT_BASE + r);
    gf_emit_commit_and_pc(r, GF_EXEC_END);
  }
  emit_str("\\) -o \\\n");

  // 3) Unified ADD / SUB / CMP / JCMP / JCMPR (GF_M_ADD .. GF_M_JCMPR_GE)
  emit_str("-size -%dc \\( ", GF_M_COMMIT_BASE);
  gf_emit_arith_cmp_step1(GF_EXEC_END);
  emit_str("\\( -size -%dc \\( ", GF_M_CMP_EQ);
  gf_emit_add_sub_finish(GF_EXEC_END);
  emit_str("\\) -o \\( ");
  gf_emit_cmp_jcmp_finish(GF_EXEC_END);
  emit_str("\\) \\) \\) -o \\\n");

  // 4) LOAD_PREP / STORE_PREP / MEM_DISPATCH + 1-fork route
  emit_str("-size +%dc -size -%dc \\( ", GF_M_LOAD_PREP - 1,
           GF_M_LOAD_DEC_0000);
  gf_emit_mem_prep_and_dispatch_unified(GF_EXEC_END);
  emit_str("\\) -o \\\n");

  // 5) LOAD_BKT_0..f (fuses hc routing and appends 'td\0')
  emit_str("-size +%dc -size -%dc \\( ", GF_M_LOAD_BKT_BASE - 1,
           GF_M_STORE_READ_BKT_BASE);
  gf_emit_size_bst(GF_M_LOAD_BKT_BASE, GF_M_LOAD_BKT_BASE + 15,
                   gf_leaf_load_bkt, NULL);
  emit_str("\\) -o \\\n");

  // 6) LOAD decode arms (GF_M_LOAD_DEC_0000 .. GF_M_LOAD_DEC_GEN)
  for (int m = 0; m < 4; m++) {
    emit_str("-size %dc \\( ", GF_M_LOAD_DEC_0000 + m);
    gf_emit_load_decode_from("t.1", gf_fast_hi16_prefix(m), GF_EXEC_END);
    emit_str("\\) -o \\\n");
  }
  emit_str("-size %dc \\( ", GF_M_LOAD_DEC_GEN);
  emit_str(GF_EXEC "-files0-from t.1 \\( -path td -o ");
  gf_emit_hi_matches_predicate();
  emit_str("\\) -fprint0 t.2 " GF_EXEC_END);
  gf_emit_load_decode_from("t.2", gf_qmarks(50), GF_EXEC_END);
  emit_str("\\) -o \\\n");

  // 7) STORE_READ_BKT_0..f (fuses hc routing)
  emit_str("-size +%dc -size -%dc \\( ", GF_M_STORE_READ_BKT_BASE - 1,
           GF_M_STORE_WRITE_BKT_BASE);
  gf_emit_size_bst(GF_M_STORE_READ_BKT_BASE, GF_M_STORE_READ_BKT_BASE + 15,
                   gf_leaf_store_bkt_read, NULL);
  emit_str("\\) -o \\\n");

  // 8) STORE filter & materialize arms (GF_M_STORE_FILT_0000 .. _GEN)
  for (int m = 0; m < 4; m++) {
    emit_str("-size %dc \\( ", GF_M_STORE_FILT_0000 + m);
    gf_emit_store_filt_and_build(m, GF_EXEC_END);
    emit_str("\\) -o \\\n");
  }
  emit_str("-size %dc \\( ", GF_M_STORE_FILT_GEN);
  gf_emit_store_filt_and_build(4, GF_EXEC_END);
  emit_str("\\) -o \\\n");

  // 9) STORE_WRITE_BKT_0..f (returns to GF_M_PC_FMT directly)
  emit_str("-size +%dc -size -%dc \\( ", GF_M_STORE_WRITE_BKT_BASE - 1,
           GF_M_PUTC);
  gf_emit_size_bst(GF_M_STORE_WRITE_BKT_BASE, GF_M_STORE_WRITE_BKT_BASE + 15,
                   gf_leaf_store_bkt_write, NULL);
  emit_str("\\) -o \\\n");

  // 10) Single-node UNMARK_U & 16-way MARK_U_0..f
  emit_str("-size %dc " GF_EXEC "a.1 ", GF_M_UNMARK_U);
  for (int x = 0; x < 16; x++) {
    emit_str("-fprintf u%x '' ", x);
  }
  gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, 15, 4, 0, 0, 0, 1,
                          GF_M_MARK_U_BASE, true);
  emit_str(GF_EXEC_END "-o \\\n");

  emit_str("-size +%dc -size -%dc \\( ", GF_M_MARK_U_BASE - 1,
           GF_M_LOAD_BKT_BASE);
  gf_emit_size_bst(GF_M_MARK_U_BASE, GF_M_MARK_U_BASE + 15, gf_leaf_mark_u,
                   NULL);
  emit_str("\\) -o \\\n");

  // 11) PUTC
  emit_str("-size %dc \\( ", GF_M_PUTC);
  gf_emit_putc_impl();
  emit_str("\\) -o \\\n");

  // 12) Cold 24-bit CHECK_V, single-node UNMARK_V2..5 & MARK_V2..5
  emit_str("-size %dc \\( ", GF_M_CHECK_V);
  gf_emit_check_v_impl(GF_EXEC_END);
  emit_str("\\) -o \\\n");

  static const int unmark_v_ids[4] = {GF_M_UNMARK_V2, GF_M_UNMARK_V3,
                                      GF_M_UNMARK_V4, GF_M_UNMARK_V5};
  static const int mark_v_bases[4] = {GF_M_MARK_V2_BASE, GF_M_MARK_V3_BASE,
                                      GF_M_MARK_V4_BASE, GF_M_MARK_V5_BASE};
  for (int vi = 0; vi < 4; vi++) {
    int nib = vi + 2;
    int uid = unmark_v_ids[vi];
    int mb = mark_v_bases[vi];
    GfVLeafCtx mctx = {mb, nib};

    emit_str("-size %dc " GF_EXEC "a.%d ", uid, nib);
    for (int x = 0; x < 16; x++) {
      emit_str("-fprintf v%d.%x '' ", nib, x);
    }
    gf_emit_size_bit_decomp(GF_DOT_SLASH_SEMI, 15, 4, 0, 0, 0, 1, mb, true);
    emit_str(GF_EXEC_END "-o \\\n");

    emit_str("-size +%dc -size -%dc \\( ", mb - 1, mb + 16);
    gf_emit_size_bst(mb, mb + 15, gf_leaf_mark_v, &mctx);
    emit_str("\\)%s", (vi < 3) ? " -o \\\n" : " ");
  }

  emit_str("\\) "); // semi
  emit_line("");

  emit_line("find -quit");
}
