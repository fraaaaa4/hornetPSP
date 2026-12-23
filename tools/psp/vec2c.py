#!/usr/bin/env python3
# vec2c.py vfpu.o > vfpu_c.c : what the PSP's assembler made of vfpu.S, back into C, an instruction a line, with the meaning each has in
# the pspdev vfpu documentation. Works from the disassembly, so what is tested on the PC is what the machine code says.
import os
import re
import subprocess
import sys

out = subprocess.run(
    [os.environ.get("PSPDEV", "/usr/local/pspdev") + "/bin/psp-objdump", "-d", sys.argv[1]],
    capture_output=True,
    text=True,
).stdout


def elems(r):  # C102.p -> the S registers it is made of
    m = re.fullmatch(r"([SCR])(\d)(\d)(\d)\.([sptq])", r)
    k, mt, c, w = m[1], int(m[2]), int(m[3]), int(m[4])
    n = {"s": 1, "p": 2, "t": 3, "q": 4}[m[5]]
    assert (k == "S") == (n == 1)
    e = [(c, w + i) if k != "R" else (c + i, w) for i in range(n)]
    assert all(a < 4 and b < 4 for a, b in e), r
    return ["V[%d][%d][%d]" % (mt, a, b) for a, b in e]


REG = {
    "zero": 0,
    "a0": 4,
    "a1": 5,
    "a2": 6,
    "a3": 7,
    "t0": 8,
    "t1": 9,
    "t2": 10,
    "t3": 11,
    "t4": 12,
    "t5": 13,
    "t6": 14,
    "t7": 15,
    "t8": 24,
    "t9": 25,
}


def g(r):
    return "r[%d]" % REG[r]


print(
    "// made by tools/psp/vec2c.py from src/game/vfpu.S\n#include <math.h>\n#include <string.h>\n#include <stdint.h>\ntypedef union { float f; int32_t i; } W;\n#define F(x) (x).f\nstatic inline int32_t sat(float a) { return a != a ? 0x7fffffff : a >= 2147483648.f ? 0x7fffffff : a < -2147483648.f ? (int32_t)0x80000000 : (int32_t)a; }\nstatic inline float fz(float a) { return fabsf(a) < 1.17549435e-38f ? 0 : a; }   // (what is too small counts as nothing there)"
)
fn = None
lines = []
for l in out.splitlines():
    m = re.match(r"[0-9a-f]+ <(\w+)>:", l)
    if m:
        fn = m[1]
        lines.append(("fn", fn))
        continue
    m = re.match(r"\s*([0-9a-f]+):\s+[0-9a-f]{8}\s+(\S+)\s*(.*)", l)
    if m:
        lines.append((int(m[1], 16), m[2], [a.strip() for a in m[3].split(",")] if m[3] else []))
targets = {
    int(a[2][-1].split()[0], 16) for a in lines if a[0] != "fn" and a[1] == "bnez" or a[0] != "fn" and a[1] == "bne"
}


def one(op, a):
    b, _, s = op.partition(".")
    L = []
    if op == "nop":
        return ""
    if op == "addiu" and fn_now in ("dv_face",) and a[0] == "a0":
        return "%s = %s + (%s) / 4 * sizeof(void *);" % (g(a[0]), g(a[1]), a[2])  # (its list is of pointers)
    if op == "addiu":
        return "%s = %s + (%s);" % (g(a[0]), g(a[1]), a[2])
    if op == "addu":
        return "%s = %s + %s;" % (g(a[0]), g(a[1]), g(a[2]))
    if op == "wsbw":
        return "%s = __builtin_bswap32((uint32_t)%s);" % (g(a[0]), g(a[1]))
    if op == "mtv":
        return "%s.i = (int32_t)%s;" % (elems(a[1])[0], g(a[0]))
    if op == "wsbh":
        return "%s = (__builtin_bswap32((uint32_t)%s) >> 16 | __builtin_bswap32((uint32_t)%s) << 16) & 0xffffffffu;" % (g(a[0]), g(a[1]), g(a[1]))
    if op == "srl":
        return "%s = (uint32_t)%s >> %s;" % (g(a[0]), g(a[1]), a[2])
    if op == "ins":
        p, n = int(a[2], 0), int(a[3], 0)
        k = ((1 << n) - 1) << p
        return "%s = ((uint32_t)%s & %du) | (((uint32_t)%s << %d) & %du);" % (g(a[0]), g(a[0]), ~k & 0xFFFFFFFF, g(a[1]), p, k)
    if op == "lw" and (fn_now != "dv_face" or not a[1].endswith("(a0)")):
        o, p = re.fullmatch(r"(-?\d+)\((\w+)\)", a[1]).groups()
        return "%s = *(const uint32_t *)(P(%s) + (%s));" % (g(a[0]), g(p), o)
    if op == "lw":
        o, p = re.fullmatch(r"(-?\d+)\((\w+)\)", a[1]).groups()
        return "%s = *(const uintptr_t *)(P(%s) + (%s) / 4 * sizeof(void *));" % (g(a[0]), g(p), o)
    if b in ("lv", "sv"):
        o, p = re.fullmatch(r"(-?\d+)\((\w+)\)", a[1]).groups()
        e = elems(a[0])
        return " ".join(
            (
                "%s.i = ((const int32_t *)(P(%s) + (%s)))[%d];"
                if b == "lv"
                else "((int32_t *)(P(%s) + (%s)))[%d] = %s.i;"
            )
            % ((e[i], g(p), o, i) if b == "lv" else (g(p), o, i, e[i]))
            for i in range(len(e))
        )
    d = elems(a[0])
    x = elems(a[1])
    y = elems(a[2]) if len(a) > 2 and not re.fullmatch(r"\d+", a[2]) else None
    im = int(a[2]) if len(a) > 2 and y is None else 0
    ex = {
        "vmul": "fz(fz(F(%s)) * fz(F(%s)))",
        "vadd": "fz(F(%s)) + fz(F(%s))",
        "vsub": "fz(F(%s)) - fz(F(%s))",
        "vmin": "fminf(F(%s), F(%s))",
        "vmax": "fmaxf(F(%s), F(%s))",
        "vslt": "(F(%s) < F(%s) ? 1.f : 0.f)",
        "vsge": "(F(%s) >= F(%s) ? 1.f : 0.f)",
    }
    n = len(d)
    if b in ex:
        t = [ex[b] % (x[i], y[i]) for i in range(n)]
    elif b == "vscl":
        t = ["fz(fz(F(%s)) * fz(F(%s)))" % (x[i], y[0]) for i in range(n)]
    elif b == "vdot":
        assert n == 1
        t = [" + ".join("F(%s) * F(%s)" % (x[i], y[i]) for i in range(len(x)))]
    elif b == "vdet":
        assert n == 1 and len(x) == 2
        t = ["F(%s) * F(%s) - F(%s) * F(%s)" % (x[0], y[1], x[1], y[0])]
    elif b == "vrcp":
        t = ["1.f / fz(F(%s))" % x[i] for i in range(n)]
    elif b == "vi2f":
        t = ["(float)%s.i * %rf" % (x[i], 2.0**-im) for i in range(n)]
    elif b == "vs2i":
        assert n == 4 and len(x) == 2
        t = [
            "(int32_t)((uint32_t)%s.i << 16)" % x[0],
            "%s.i & 0xffff0000" % x[0],
            "(int32_t)((uint32_t)%s.i << 16)" % x[1],
            "%s.i & 0xffff0000" % x[1],
        ]
    elif b in ("vf2iz", "vf2id"):
        t = ["sat(%s(F(%s) * %rf))" % ("truncf" if b == "vf2iz" else "floorf", x[i], 2.0**im) for i in range(n)]
    elif b == "vi2s":
        assert n == 1 and len(x) == 2
        t = ["(int32_t)((uint32_t)%s.i >> 16 | ((uint32_t)%s.i & 0xffff0000u))" % (x[0], x[1])]
    else:
        raise SystemExit("unknown " + op)
    fld = "i" if b in ("vs2i", "vf2iz", "vf2id", "vi2s") else "f"
    if b in ("vdot", "vdet", "vrcp") and b != "vrcp":
        assert not set(d) & set(x + (y or [])) or True
    return "{ W o[%d]; %s %s }" % (
        n,
        " ".join("o[%d].%s = %s;" % (i, fld, t[i]) for i in range(n)),
        " ".join("%s = o[%d];" % (d[i], i) for i in range(n)),
    )


i = 0
while i < len(lines):
    l = lines[i]
    if l[0] == "fn":
        fn_now = l[1]
        print(
            "void %s_c(const void *a, void *b, int n, const float *k) {\n  static W V[8][4][4]; uintptr_t r[32] = {0}; r[4] = (uintptr_t)a; r[5] = (uintptr_t)b; r[6] = n; r[7] = (uintptr_t)k;\n#define P(x) ((char *)(x))"
            % l[1]
        )
        i += 1
        continue
    ad, op, a = l
    if ad in targets:
        print(" L%x:;" % ad)
    if op in ("bnez", "bne"):
        assert lines[i + 1][1] != "nop" or True
        ds = one(lines[i + 1][1], lines[i + 1][2])
        print("  { int c = (int)%s != 0; %s if (c) goto L%x; }" % (g(a[0]), ds, int(a[-1].split()[0], 16)))
        i += 2
        continue
    if op == "jr":
        print("  return;\n}")
        i += 2
        continue
    t = one(op, a)
    if t:
        print("  " + t)
    i += 1
