#!/usr/bin/env python3
"""Translate Rinha's pure-Python FairPlay PRF and key kernel to C.

Reads /tmp/opencode/Rinha (or RINHA_DIR) and writes:
  fp_rinha_tables.c  - the 1,221,172-byte decompressed lookup tables
  fp_rinha.c         - PRF, kernel, table readers, and public entry points
  fp_rinha.h         - declarations
"""
import ast
import os
import struct
import sys
import zlib

RINHA = os.environ.get("RINHA_DIR", "/tmp/opencode/Rinha")
OUT = os.environ.get("OUT_DIR", "/home/ubuntu/sonix-player-tempotec-v1/sonix-player/src/system/streaming")
sys.path.insert(0, RINHA)

from rinha import prf as rinha_prf  # noqa: E402
from rinha import constants as rinha_const  # noqa: E402

# ---------------------------------------------------------------------------
# tables
# ---------------------------------------------------------------------------
raw = zlib.decompress(open(os.path.join(RINHA, "rinha/data/tables.zlib"), "rb").read())
assert raw[:8] == b"RNHTBL01", raw[:8]
lens = struct.unpack_from("<9I", raw, 8)
parts = []
pos = 8 + 36
for ln in lens:
    parts.append(raw[pos:pos + ln])
    pos += ln
assert pos == len(raw), (pos, len(raw))
assert lens == (65536, 131072, 4488, 35904, 35904, 431584, 35904, 431584, 49152), lens

off = 44
offs = {}
names = ["RO", "RO2", "TA_INIT", "TA_L08", "TA_MID", "TB_MID", "TA_FIN", "TB_FIN", "EP"]
for name, ln in zip(names, lens):
    offs[name] = off
    off += ln
assert off == len(raw), (off, len(raw))

with open(os.path.join(OUT, "fp_rinha_tables.c"), "w") as f:
    f.write("// Generated from Rinha's rinha/data/tables.zlib (decompressed, RNHTBL01).\n")
    f.write("// Do not edit by hand; see tools/fairplay/gen_rinha.py.\n")
    f.write("#include <stdint.h>\n\n")
    f.write("const uint8_t fp_rinha_tables[%d] = {\n" % len(raw))
    for i in range(0, len(raw), 16):
        chunk = raw[i:i + 16]
        f.write("\t" + ",".join("0x%02x" % b for b in chunk) + ",\n")
    f.write("};\n\n")
    f.write("const uint8_t fp_final_lut[8][256] = {\n")
    for row in rinha_const.FINAL_LUT:
        assert len(row) == 256
        f.write("\t{" + ",".join("0x%02x" % b for b in row) + "},\n")
    f.write("};\n")

# ---------------------------------------------------------------------------
# C expression emitter
# ---------------------------------------------------------------------------
ARRAY_NAMES = {"A", "A_init", "B", "C", "O", "RO", "m", "b", "ta", "ta_0", "ta_m", "ta_f",
               "tb_0", "tb_m", "tb_f"}


def cname(name):
    if name in ARRAY_NAMES:
        return name
    return "x_" + name


def cexpr(node):
    if isinstance(node, ast.Constant):
        if isinstance(node.value, bool):
            return "1ULL" if node.value else "0ULL"
        if isinstance(node.value, int):
            v = node.value
            if v < 0:
                return "((uint64_t)(%dLL))" % v
            return "0x%xULL" % v
        raise ValueError("unsupported constant %r" % (node.value,))
    if isinstance(node, ast.Name):
        return cname(node.id)
    if isinstance(node, ast.BinOp):
        a = cexpr(node.left)
        b = cexpr(node.right)
        op = {
            ast.Add: "+", ast.Sub: "-", ast.Mult: "*", ast.BitAnd: "&",
            ast.BitOr: "|", ast.BitXor: "^", ast.LShift: "<<", ast.RShift: ">>",
            ast.Mod: "%",
        }.get(type(node.op))
        if op is None:
            raise ValueError("unsupported binop %s" % type(node.op).__name__)
        return "((%s) %s (%s))" % (a, op, b)
    if isinstance(node, ast.UnaryOp):
        if isinstance(node.op, ast.Invert):
            return "((~(uint64_t)(%s)))" % cexpr(node.operand)
        raise ValueError("unsupported unary %s" % type(node.op).__name__)
    if isinstance(node, ast.Compare):
        if len(node.ops) != 1:
            raise ValueError("chained compare")
        a = cexpr(node.left)
        b = cexpr(node.comparators[0])
        op = {
            ast.Eq: "==", ast.NotEq: "!=", ast.Lt: "<", ast.LtE: "<=",
            ast.Gt: ">", ast.GtE: ">=",
        }.get(type(node.ops[0]))
        if op is None:
            raise ValueError("unsupported compare %s" % type(node.ops[0]).__name__)
        return "((uint64_t)((%s) %s (%s)))" % (a, op, b)
    if isinstance(node, ast.IfExp):
        return "((%s) ? (%s) : (%s))" % (cexpr(node.test), cexpr(node.body), cexpr(node.orelse))
    if isinstance(node, ast.Subscript):
        if not isinstance(node.value, ast.Name):
            raise ValueError("subscript of non-name")
        if isinstance(node.slice, ast.Slice):
            raise ValueError("slice in expression")
        return "((uint64_t)(%s[(size_t)(%s)]))" % (cname(node.value.id), cexpr(node.slice))
    if isinstance(node, ast.Call):
        fn = node.func
        if not isinstance(fn, ast.Name):
            raise ValueError("call of non-name")
        if fn.id == "_r1":
            args = node.args
            ta = args[0].id
            ea = cexpr(args[4])
            sz = cexpr(args[5])
            return "fp_rd1(%s, %s, (int)(%s))" % (ta, ea, sz)
        if fn.id == "_r":
            args = node.args
            ta = args[0].id
            tb = args[1].id
            ea = cexpr(args[5])
            sz = cexpr(args[6])
            return "fp_rd(%s, %s, %s, (int)(%s))" % (ta, tb, ea, sz)
        if fn.id in ("rol8", "ror8"):
            return "fp_%s(%s, (int)(%s))" % (fn.id, cexpr(node.args[0]), cexpr(node.args[1]))
        raise ValueError("unsupported call %s" % fn.id)
    raise ValueError("unsupported node %s: %s" % (type(node).__name__, ast.unparse(node)[:120]))


def collect_scalar_names(fn, skip_names):
    names = set()
    for stmt in fn.body:
        if isinstance(stmt, ast.Assign):
            for t in stmt.targets:
                if isinstance(t, ast.Name) and t.id not in skip_names:
                    names.add(t.id)
    return sorted(names)


def emit_assign(stmt, out, indent="\t"):
    if len(stmt.targets) != 1:
        raise ValueError("multiple targets")
    t = stmt.targets[0]
    val = cexpr(stmt.value)
    if isinstance(t, ast.Name):
        out.append("%s%s = %s;" % (indent, cname(t.id), val))
    elif isinstance(t, ast.Subscript):
        if not isinstance(t.value, ast.Name):
            raise ValueError("subscript target non-name")
        out.append("%s%s[(size_t)(%s)] = %s;" % (indent, cname(t.value.id), cexpr(t.slice), val))
    else:
        raise ValueError("unsupported target %s" % ast.unparse(t))


# ---------------------------------------------------------------------------
# PRF
# ---------------------------------------------------------------------------
def gen_prf():
    tree = ast.parse(open(os.path.join(RINHA, "rinha/prf.py")).read())
    fns = {n.name: n for n in tree.body if isinstance(n, ast.FunctionDef)}
    out = []
    out.append("// Generated from Rinha's rinha/prf.py. Do not edit by hand.")
    out.append("#pragma GCC optimize (\"O0\")")
    out.append("#include \"fp_rinha.h\"")
    out.append("#include <stdint.h>")
    out.append("#include <string.h>")
    out.append("")
    out.append("extern const uint8_t fp_rinha_tables[];")
    out.append("")
    out.append("#define FP_OFF_RO %d" % offs["RO"])
    out.append("#define FP_OFF_RO2 %d" % offs["RO2"])
    out.append("#define FP_OFF_TA_INIT %d" % offs["TA_INIT"])
    out.append("#define FP_OFF_TA_L08 %d" % offs["TA_L08"])
    out.append("#define FP_OFF_TA_MID %d" % offs["TA_MID"])
    out.append("#define FP_OFF_TB_MID %d" % offs["TB_MID"])
    out.append("#define FP_OFF_TA_FIN %d" % offs["TA_FIN"])
    out.append("#define FP_OFF_TB_FIN %d" % offs["TB_FIN"])
    out.append("#define FP_OFF_EP %d" % offs["EP"])
    out.append("")
    out.append("static const uint8_t B1_INIT[64] = {%s};" % ",".join("0x%02x" % b for b in rinha_prf.B1_INIT))
    out.append("static const uint8_t B2_INIT[64] = {%s};" % ",".join("0x%02x" % b for b in rinha_prf.B2_INIT))
    out.append("static const uint8_t RO1[64] = {%s};" % ",".join("0x%02x" % b for b in rinha_prf.RO1))
    out.append("static const uint8_t RO2[64] = {%s};" % ",".join("0x%02x" % b for b in rinha_prf.RO2))
    out.append("")
    out.append("""static uint64_t fp_rol8(uint64_t x, int r) {
\tx &= 0xff;
\treturn ((x << r) | (x >> (8 - r))) & 0xff;
}
static uint64_t fp_ror8(uint64_t x, int r) {
\tx &= 0xff;
\treturn ((x >> r) | (x << (8 - r))) & 0xff;
}
static int fp_mod_pos(int a, int n) {
\tint r = a % n;
\treturn r < 0 ? r + n : r;
}
static void fp_loop_328_1312(const uint8_t *inp, size_t n, uint64_t A[328]) {
\tfor (int i = 0; i < 328; i++) {
\t\tA[i] = inp[(size_t)i % n];
\t}
\tfor (int t = 0; t < 1312; t++) {
\t\tint i = t % 328;
\t\tuint64_t v = A[i] ^ fp_rol8(A[(i + 328 - 13) % 328], 3);
\t\tv = (v + fp_rol8(A[(i + 328 - 57) % 328], 5) -
\t\t     fp_rol8(A[(i + 328 - 155) % 328], 7)) & 0xff;
\t\tA[i] = v;
\t}
}
static void fp_tail_fold(uint64_t *O, int N, const uint64_t *A, const uint64_t *B,
\t\t\t\t\t\t const uint64_t *C, int underflow_u32) {
\tfor (int i = 0; i < 64; i++) O[i % N] ^= C[i];
\tfor (int i = 0; i < 64; i++) O[i % N] ^= B[i];
\tfor (int i = 0; i < 328; i++) O[i % N] ^= A[i];
\tfor (int t = 0; t < 256; t++) {
\t\tint i1, i2, i3;
\t\tif (underflow_u32) {
\t\t\ti1 = (int)(((uint32_t)(N + t - 7)) % (uint32_t)N);
\t\t\ti2 = (int)(((uint32_t)(N + t - 37)) % (uint32_t)N);
\t\t\ti3 = (int)(((uint32_t)(N + t - 177)) % (uint32_t)N);
\t\t} else {
\t\t\ti1 = fp_mod_pos(t - 7, N);
\t\t\ti2 = fp_mod_pos(t - 37, N);
\t\t\ti3 = fp_mod_pos(t - 177, N);
\t\t}
\t\tO[t % N] ^= fp_rol8(O[i1], 1) ^ fp_ror8(O[i2], 2) ^ fp_ror8(O[i3], 3);
\t}
}
""")

    def emit_stage(fn, stage_no):
        skip = {"A", "A_init", "B", "C", "O", "RO"}
        scalars = collect_scalar_names(fn, skip)
        # n and N are assigned in setup; keep them in scalars
        out.append("static void fp_prf_stage%d(const uint8_t *in, size_t in_len, uint8_t *out, int *out_len) {" % stage_no)
        out.append("\tuint64_t A[328], A_init[328], B[64], C[64], O[256];")
        out.append("\tconst uint8_t *RO = NULL;")
        for name in scalars:
            out.append("\tuint64_t x_%s = 0;" % name)
        out.append("\t(void)RO;")
        if stage_no == 2:
            out.append("\t(void)out_len;")
        if scalars:
            out.append("\t" + " ".join("(void)x_%s;" % n for n in scalars))
        for stmt in fn.body:
            if isinstance(stmt, ast.Assign):
                t = stmt.targets[0]
                # setup specials
                if isinstance(t, ast.Name) and t.id == "n":
                    out.append("\tx_n = in_len;")
                    continue
                if isinstance(t, ast.Name) and t.id == "N":
                    if stage_no == 1:
                        out.append("\t{ uint64_t sum = 0; for (uint64_t i = 0; i < x_n + 355; i++) sum += in[(size_t)(i % x_n)];")
                        out.append("\t  x_N = 80 + (5 + 121 - (sum % 121)) % 121; }")
                    else:
                        out.append("\tx_N = 20;")
                    continue
                if isinstance(t, ast.Name) and t.id == "A":
                    out.append("\tfp_loop_328_1312(in, in_len, A);")
                    continue
                if isinstance(t, ast.Name) and t.id == "B":
                    init = "B1_INIT" if stage_no == 1 else "B2_INIT"
                    out.append("\tfor (int i = 0; i < 64; i++) B[i] = %s[i];" % init)
                    continue
                if isinstance(t, ast.Name) and t.id == "C":
                    out.append("\tmemset(C, 0, sizeof(C));")
                    continue
                if isinstance(t, ast.Name) and t.id == "RO":
                    out.append("\tRO = %s;" % ("RO1" if stage_no == 1 else "RO2"))
                    continue
                if isinstance(t, ast.Name) and t.id == "A_init":
                    out.append("\tmemcpy(A_init, A, sizeof(A));")
                    continue
                if isinstance(t, ast.Name) and t.id == "O":
                    if isinstance(stmt.value, ast.Call) and isinstance(stmt.value.func, ast.Name) and stmt.value.func.id == "_tail_fold":
                        under = 0 if stage_no == 1 else 1
                        out.append("\tfp_tail_fold(O, (int)x_N, A, B, C, %d);" % under)
                    else:
                        fill = 0x35 if stage_no == 1 else 0xC5
                        out.append("\tfor (int i = 0; i < (int)x_N; i++) O[i] = 0x%x;" % fill)
                    continue
                emit_assign(stmt, out)
            elif isinstance(stmt, ast.Return):
                if stage_no == 1:
                    out.append("\t*out_len = (int)x_N;")
                    out.append("\tfor (int i = 0; i < (int)x_N; i++) out[i] = (uint8_t)(O[i] ^ 0x35);")
                else:
                    out.append("\tfor (int i = 0; i < 20; i++) out[i] = (uint8_t)((O[i] + 0x40) & 0xff);")
                out.append("\treturn;")
            else:
                raise ValueError("unexpected stmt in %s: %s" % (fn.name, ast.unparse(stmt)[:100]))
        out.append("}")
        out.append("")

    emit_stage(fns["stage1"], 1)
    emit_stage(fns["stage2"], 2)
    out.append("""void fp_prf_tail1(const uint8_t *dev, size_t dev_len, uint8_t tail1[18]) {
\tuint8_t mid_mem[256], mid_unmasked[256], raw[20];
\tint n = 0;
\tfp_prf_stage1(dev, dev_len, mid_mem, &n);
\tfor (int i = 0; i < n; i++) mid_unmasked[i] = (uint8_t)(mid_mem[i] ^ 0x35);
\tfp_prf_stage2(mid_unmasked, (size_t)n, raw, NULL);
\tfor (int i = 0; i < 18; i++) tail1[i] = (uint8_t)((raw[i] + 0xc0) & 0xff);
}
""")
    return "\n".join(out)


# ---------------------------------------------------------------------------
# kernel
# ---------------------------------------------------------------------------
def gen_kernel():
    tree = ast.parse(open(os.path.join(RINHA, "rinha/kernel.py")).read())
    fn = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "derive_raw_key_words"][0]
    skip = {"m", "b", "ta", "ta_0", "ta_m", "ta_f", "tb_0", "tb_m", "tb_f"}
    # collect scalar names only from statements we translate
    scalars = set()
    for stmt in fn.body:
        if isinstance(stmt, ast.Assign):
            t = stmt.targets[0]
            if isinstance(t, ast.Name):
                if t.id in skip or t.id in ("_r1", "_r"):
                    continue
                scalars.add(t.id)
    out = []
    out.append("// Generated from Rinha's rinha/kernel.py. Do not edit by hand.")
    out.append("#include \"fp_rinha.h\"")
    out.append("#include <stdint.h>")
    out.append("#include <string.h>")
    out.append("")
    out.append("extern const uint8_t fp_rinha_tables[];")
    out.append("")
    out.append("""static uint64_t fp_rd_bytes(const uint8_t *p, int sz) {
\tuint64_t v = 0;
\tfor (int i = 0; i < sz; i++) v |= (uint64_t)p[i] << (8 * i);
\treturn v;
}
static const uint8_t *fp_ep_page(uint64_t pg) {
\tstatic const uint64_t pages[12] = {
\t\t0x7FFFBDA93000ULL, 0x7FFFBDAC1000ULL, 0x7FFFBDAC9000ULL, 0x7FFFBDAEE000ULL,
\t\t0x7FFFBDAFC000ULL, 0x7FFFBDB01000ULL, 0x7FFFBDB0C000ULL, 0x7FFFBDB0D000ULL,
\t\t0x7FFFBDB0E000ULL, 0x7FFFBDB29000ULL, 0x7FFFBDB3D000ULL, 0x7FFFBDB4D000ULL,
\t};
\tfor (int i = 0; i < 12; i++) {
\t\tif (pages[i] == pg) return fp_rinha_tables + FP_OFF_EP + (size_t)i * 4096;
\t}
\treturn fp_rinha_tables + FP_OFF_EP;
}
static uint64_t fp_rd1(const uint8_t *ta, uint64_t ea, int sz) {
\tif (ea >= 0x7FFFBF55F000ULL && ea < 0x7FFFBF560188ULL) {
\t\treturn fp_rd_bytes(ta + (ea - 0x7FFFBF55F000ULL), sz);
\t}
\tif (ea >= 0x7FFFBDFF0000ULL && ea < 0x7FFFBE000000ULL) {
\t\treturn fp_rd_bytes(fp_rinha_tables + FP_OFF_RO + (ea - 0x7FFFBDFF0000ULL), sz);
\t}
\tif (ea >= 0x7FFFBE110000ULL && ea < 0x7FFFBE130000ULL) {
\t\treturn fp_rd_bytes(fp_rinha_tables + FP_OFF_RO2 + (ea - 0x7FFFBE110000ULL), sz);
\t}
\tuint64_t pg = ea & ~0xFFFULL;
\treturn fp_rd_bytes(fp_ep_page(pg) + (ea - pg), sz);
}
static uint64_t fp_rd(const uint8_t *ta, const uint8_t *tb, uint64_t ea, int sz) {
\tif (ea >= 0x7FFFBF55F000ULL && ea < 0x7FFFBF560188ULL) {
\t\treturn fp_rd_bytes(ta + (ea - 0x7FFFBF55F000ULL), sz);
\t}
\tif (ea >= 0x7FFFBF5A5000ULL && ea < 0x7FFFBF5B22BCULL) {
\t\treturn fp_rd_bytes(tb + (ea - 0x7FFFBF5A5000ULL), sz);
\t}
\tif (ea >= 0x7FFFBDFF0000ULL && ea < 0x7FFFBE000000ULL) {
\t\treturn fp_rd_bytes(fp_rinha_tables + FP_OFF_RO + (ea - 0x7FFFBDFF0000ULL), sz);
\t}
\tif (ea >= 0x7FFFBE110000ULL && ea < 0x7FFFBE130000ULL) {
\t\treturn fp_rd_bytes(fp_rinha_tables + FP_OFF_RO2 + (ea - 0x7FFFBE110000ULL), sz);
\t}
\tuint64_t pg = ea & ~0xFFFULL;
\treturn fp_rd_bytes(fp_ep_page(pg) + (ea - pg), sz);
}
""")
    out.append("int fp_kernel(const uint8_t mat16[16], const uint8_t mat16_67[51], const uint8_t b1[23], uint32_t words[4]) {")
    out.append("\tuint8_t m[67], b[23], ta[4488], ta_0[4488], ta_m[4488], ta_f[4488];")
    out.append("\tconst uint8_t *tb_0 = NULL, *tb_m = NULL, *tb_f = NULL;")
    out.append("\tmemcpy(m, mat16, 16); memcpy(m + 16, mat16_67, 51);")
    out.append("\tmemcpy(b, b1, 23);")
    out.append("\tmemcpy(ta, fp_rinha_tables + FP_OFF_TA_INIT, 4488);")
    for name in sorted(scalars):
        out.append("\tuint64_t x_%s = 0;" % name)
    out.append("\t(void)tb_0; (void)tb_m; (void)tb_f;")
    if scalars:
        out.append("\t" + " ".join("(void)x_%s;" % n for n in sorted(scalars)))
    for stmt in fn.body:
        if isinstance(stmt, ast.Assign):
            t = stmt.targets[0]
            if isinstance(t, ast.Tuple):
                continue  # _load_tables()
            if isinstance(t, ast.Name):
                if t.id in ("m", "b", "ta", "_r1", "_r"):
                    continue
                if t.id in ("ta_0", "ta_m", "ta_f"):
                    table = {"ta_0": "TA_L08", "ta_m": "TA_MID", "ta_f": "TA_FIN"}[t.id]
                    out.append("\tmemcpy(%s, fp_rinha_tables + FP_OFF_%s + (size_t)x_sel * 4488, 4488);" % (t.id, table))
                    continue
                if t.id in ("tb_0", "tb_m", "tb_f"):
                    table = {"tb_0": "TB_MID", "tb_m": "TB_MID", "tb_f": "TB_FIN"}[t.id]
                    out.append("\t%s = fp_rinha_tables + FP_OFF_%s + (size_t)x_sel * 53948;" % (t.id, table))
                    continue
            emit_assign(stmt, out)
        elif isinstance(stmt, ast.For):
            # for _i in (36, 38, ...): _v = ta[_i]; ta_0[_i] = _v; ...
            indices = [int(e.value) for e in stmt.iter.elts]
            out.append("\t{ static const int idx[] = {%s};" % ",".join(str(i) for i in indices))
            out.append("\t  for (size_t k = 0; k < sizeof(idx) / sizeof(idx[0]); k++) {")
            out.append("\t    int i = idx[k]; uint8_t v = ta[i]; ta_0[i] = v; ta_m[i] = v; ta_f[i] = v;")
            out.append("\t  } }")
        elif isinstance(stmt, ast.Return):
            out.append("\twords[0] = (uint32_t)x_w0; words[1] = (uint32_t)x_w1; words[2] = (uint32_t)x_w2; words[3] = (uint32_t)x_w3;")
            out.append("\treturn (int)x_sel;")
        elif isinstance(stmt, ast.Expr):
            continue  # docstring
        else:
            raise ValueError("unexpected stmt in kernel: %s" % ast.unparse(stmt)[:100])
    out.append("}")
    out.append("")
    return "\n".join(out)


with open(os.path.join(OUT, "fp_rinha.c"), "w") as f:
    f.write(gen_prf())
    f.write("\n")
    f.write(gen_kernel())

with open(os.path.join(OUT, "fp_rinha.h"), "w") as f:
    f.write("""#ifndef FP_RINHA_H
#define FP_RINHA_H

#include <stddef.h>
#include <stdint.h>

// Native FairPlay key derivation, translated from Rinha's pure-Python PRF and
// key kernel. fp_prf_tail1 expands device_infos[8] into the 18-byte tail1;
// fp_kernel consumes the 90 unmasked bytes from the contentKey and returns the
// selector (0..7) and four key words.
void fp_prf_tail1(const uint8_t *dev, size_t dev_len, uint8_t tail1[18]);
int fp_kernel(const uint8_t mat16[16], const uint8_t mat16_67[51], const uint8_t b1[23],
              uint32_t words[4]);

#endif
""")

print("generated fp_rinha.c (%d bytes), fp_rinha_tables.c (%d bytes)" % (
    os.path.getsize(os.path.join(OUT, "fp_rinha.c")),
    os.path.getsize(os.path.join(OUT, "fp_rinha_tables.c"))))
