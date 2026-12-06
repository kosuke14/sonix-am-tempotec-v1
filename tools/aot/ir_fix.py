#!/usr/bin/env python3
"""Sanitises mctoll's lifted IR for llc.

The ARM raiser emits constructs llc rejects on real binaries:
- indirectbr with an i32 operand and no successors -> unreachable;
- indirectbr with an i32 operand and successors -> the operand cast to ptr.

The list grows as llc names the next construct. Run between mctoll and llc.
"""
import re
import sys


def fix(text: str) -> str:
    # indirectbr i32 <any>, []  -- no destinations: the block cannot branch.
    text = re.sub(r"^(\s*)indirectbr i32 [^,]+, \[\]\s*$",
                  r"\1unreachable", text, flags=re.M)
    # indirectbr i32 <operand>, [labels] -- the operand must be a pointer.
    text = re.sub(r"indirectbr i32 (%[^\s,]+), \[",
                  r"indirectbr ptr (inttoptr (i32 \1 to ptr)), [", text)
    text = re.sub(r"indirectbr i32 (undef), \[", r"indirectbr ptr undef, [", text)
    # mctoll's unmapped values raise as <badref> operands; undef keeps the
    # dataflow and the executed paths re-define them.
    text = text.replace("<badref>", "undef")
    # mctoll's dropped operands print as <null operand!> in phi lists; undef
    # keeps the block join well-formed.
    text = text.replace("<null operand!>", "undef")
    # A phi over a void-producing region is a dropped dataflow: route it to
    # a fresh unreachable block instead of asking llc to type a void phi.
    text = re.sub(r"phi void [^\n]*(?:\n\s*\[ [^\n]*\])*",
                  "br label %ec3_dropped", text)
    # Malformed returns the raiser left behind.
    text = re.sub(r"^\s*ret void [^\n]*\n", "\n", text, flags=re.M)
    # Stores to an undefined pointer: the value is dropped, the store with
    # it (the pointer is never dereferenceable).
    text = re.sub(r"^(\s*)store [^\n]*, (ptr )?undef, align \d+\n", r"\1", text, flags=re.M)
    # The dropped-phi target block: one per function that needs it, appended
    # before the next "define" (or at the end of the file).
    # The implicit counter breaks on forward block references; naming every
    # entity (values v<N>, blocks b<N>) removes the shared counter entirely.
    def rename_fn(match):
        body = match.group(0)
        # label definitions first
        body = re.sub(r"^(\d+):", r"b\1:", body, flags=re.M)
        # branch targets
        body = re.sub(r"label %(\d+)", r"label %b\1", body)
        # phi predecessors: the trailing %N of each incoming pair
        body = re.sub(r"(\[ [^,\]]+, )%(\d+)( ?\])", r"\1%b\2\3", body)
        # every remaining numbered token is a value
        body = re.sub(r"%(\d+)", r"%v\1", body)
        return body
    text = re.sub(r"define [^\n]*\n(?:(?!define ).)*?\n}", rename_fn, text, flags=re.S)
    text = re.sub(r"^\s*(?:%\w+ = )?(?:and|or|xor|add|sub|mul|shl|lshr|ashr|icmp|load|store|trunc|sext|zext|inttoptr|ptrtoint|getelementptr|bitcast) void [^\n]*\n",
                  "", text, flags=re.M)
    # A trunc of a pointer value: the raised code kept a pointer where the
    # ARM code had an address-typed int; ptrtoint is the honest form.
    # The trunc-from-ptr: ptrtoint when the value really is a pointer
    # (produced by getelementptr/inttoptr), a plain i32 trunc otherwise.
    # The per-function value types: ptr (getelementptr/inttoptr), i1
    # (icmp, load i1), i32 (everything else). Keyed by the defining
    # function's define line, since the numbering repeats across functions.
    vtypes = {}
    _vf = None
    for line3 in text.split("\n"):
        if line3.startswith("define "):
            _vf = line3
            continue
        m = re.match(r"^  (%v[0-9]+) = ([a-z0-9]+)", line3)
        if m and _vf is not None:
            kind = m.group(2)
            if kind in ("getelementptr", "inttoptr"):
                vtypes[(_vf, m.group(1))] = "ptr"
            elif kind == "call" and " ptr @" in line3:
                vtypes[(_vf, m.group(1))] = "ptr"
            elif kind in ("icmp", "load") and " i1," in line3:
                vtypes[(_vf, m.group(1))] = "i1"
            else:
                vtypes[(_vf, m.group(1))] = "i32"
    # The strays from an earlier state: ptrtoint of an i32-typed value.
    def ptrtoint_fix(m):
        val = m.group(2)
        if val.startswith("%stack.") or val in ptr_typed2:
            return m.group(0)
        return "%strunc i32 %s to %s" % (m.group(1), val, m.group(3))
    text = re.sub(r"^(\s*%\w+ = )ptrtoint ptr (%[^,]+) to (i[0-9]+)$",
                  ptrtoint_fix, text, flags=re.M)

    # The trunc-from-ptr pass: per function (the vtypes key needs the
    # enclosing define), i1 sources zext, i32 sources are copies, real
    # pointers ptrtoint.
    out3 = []
    _tfn = None
    for line3 in text.split("\n"):
        if line3.startswith("define "):
            _tfn = line3
            out3.append(line3)
            continue
        m = re.match(r"^  (%v[0-9]+) = trunc ptr (%v[0-9]+) to (i[0-9]+)$", line3)
        if m:
            src = m.group(2)
            ty = vtypes.get((_tfn, src), "i32")
            if ty == "i1":
                out3.append("  %s = zext i1 %s to %s" % (m.group(1), src, m.group(3)))
            elif ty == "ptr":
                out3.append("  %s = ptrtoint ptr %s to %s" % (m.group(1), src, m.group(3)))
            else:
                out3.append("  %s = add i32 %s, 0" % (m.group(1), src))
            continue
        out3.append(line3)
    text = "\n".join(out3)
    # Pointer arithmetic the raiser emitted as add/sub on ptr: ptrtoint the
    # pointer, do the integer math, inttoptr back at the users that need a
    # pointer. The simplest well-formed form: ptrtoint into a fresh value.
    def ptr_arith(m):
        op, lhs, rhs = m.group(2), m.group(3), m.group(4)
        return ("%s.p = ptrtoint ptr %s to i32\n  %s = %s i32 %s.p, %s"
                % (m.group(1).strip().lstrip("%").replace(" = ", ""), lhs,
                   m.group(1).strip().split(" = ")[0], op, lhs, rhs))
    # The consumer of the ptrtoint'd value typed as ptr on the right side.
    # The right-side pointer: the stack slot the raiser models, addressed as
    # an integer offset in the ARM code.
    # The right-side pointer, addressed as an integer: a real ptrtoint
    # instruction before the consumer. The pointer itself may be a value
    # mctoll defined as i32 (the ARM code treated it as an address); the
    # i32 form is already correct, so only true ptr values need the cast.
    p2i = [0]
    out2 = []
    # The values ALREADY typed as i32 by their own definitions: the p2i pass
    # must not re-cast them.
    i32_typed = set()
    for line3 in text.split("\n"):
        m = re.match(r"^  (%v[0-9]+) = (?:phi|add|sub|mul|and|or|xor|icmp|load i1|load i32|lshr|shl|trunc) ", line3)
        if m:
            i32_typed.add(m.group(1))
    for line2 in text.split("\n"):
        if line2.startswith("define "):
            _p2i_fn = line2
        m3 = re.match(r"^(\s*%\w+) = (shl|lshr|ashr) ptr (\S+), i32 (\S+)$", line2)
        if m3:
            if vtypes.get((_p2i_fn, m3.group(3)), "i32") == "i32":
                out2.append("%s = %s i32 %s, %s"
                            % (m3.group(1), m3.group(2), m3.group(3), m3.group(4)))
                continue
            if m3.group(3).startswith("%stack."):
                p2i[0] += 1
                out2.append("  %%p2i_%d = ptrtoint ptr %s to i32" % (p2i[0], m3.group(3)))
                out2.append("%s = %s i32 %%p2i_%d, %s"
                            % (m3.group(1), m3.group(2), p2i[0], m3.group(4)))
            else:
                out2.append("%s = %s i32 %s, %s"
                            % (m3.group(1), m3.group(2), m3.group(3), m3.group(4)))
            continue
            m1 = re.match(r"^(\s*%\w+) = (add|sub|mul|and|or|xor) ptr (\S+), i32 (\S+)$", line2)
            if m1:
                if vtypes.get((_p2i_fn, m1.group(3)), "i32") == "i32":
                    # The pointer operand is already an i32 value: plain add.
                    out2.append("%s = %s i32 %s, %s"
                                % (m1.group(1), m1.group(2), m1.group(3), m1.group(4)))
                    continue
                p2i[0] += 1
                out2.append("  %%p2i_%d = ptrtoint ptr %s to i32" % (p2i[0], m1.group(3)))
                out2.append("%s = %s i32 %%p2i_%d, %s"
                            % (m1.group(1), m1.group(2), p2i[0], m1.group(4)))
                continue
            m2 = re.match(r"^(\s*%\w+ = (?:add|sub|mul|and|or|xor) i32 [^,]+), ptr (\S+)$", line2)
            if m2:
                rhs = m2.group(2)
                if vtypes.get((_p2i_fn, rhs), "i32") == "i32":
                    out2.append(m2.group(1) + ", " + rhs)
                    continue
                if rhs.startswith("%stack."):
                    # A real pointer (the raiser's stack slot): ptrtoint it.
                    p2i[0] += 1
                    out2.append("  %%p2i_%d = ptrtoint ptr %s to i32" % (p2i[0], rhs))
                    out2.append(m2.group(1) + ", %p2i_" + str(p2i[0]))
                    continue
            else:
                # An i32-valued name: the ARM code computed the address as an
                # integer; the add is integer arithmetic on it.
                out2.append(m2.group(1) + ", " + rhs)
            continue
        out2.append(line2)
    text = "\n".join(out2)
    # Calls with a trailing bare `undef` argument: type it as i32 (the
    # raiser's working type) so the call is well-formed.
    text = re.sub(r"(call void @[^(]+\([^)]*), undef\)", r"\1, i32 undef)", text)
    # Shift/rotate with a dropped operand: the shift amount is undefined,
    # the mipsel code keeps the operation with an undef amount.
    text = re.sub(r"^(\s*%\w+ = (?:shl|lshr|ashr) i32 [^,]+), void undef$",
                  r"\1, undef", text, flags=re.M)
    text = re.sub(r"^(\s*%\w+ = (?:and|or|xor|add|sub|mul) i32 [^,]+), void undef$",
                  r"\1, undef", text, flags=re.M)
    # Stores of values the dropped instructions used to define: the store
    # goes with its (now undefined) source.
    # The general case: a store whose source value no longer exists (the
    # dropped instruction was its only producer). Run AFTER the numbering
    # pass and repeat until stable, collecting the dead def-use chains.
    # Stores into an inttoptr'd constant and stores whose source the
    # dropped instructions used to define.
    text = re.sub(r"^\s*store i32 %v[0-9]+, ptr inttoptr \(i32 [0-9]+ to ptr\), align \d+\n",
                  "", text, flags=re.M)

    def drop_undefined_uses(t):
        # The numbering is per-function: v<N> in one function has nothing to
        # do with v<N> in another, so the defined/used walk is scoped to each
        # define-block.
        out = []
        defined = set()
        body = []

        def flush_body():
            nonlocal defined, body
            if body:
                out.extend(body)
            body = []
            defined = set()

        for line in t.splitlines():
            if line.startswith("define "):
                flush_body()
                out.append(line)
                continue
            if line.startswith("}"):
                flush_body()
                out.append(line)
                continue
            m = re.match(r"^  ((?:%v[0-9]+|%sext_[0-9]+)) =", line)
            if m:
                defined.add(m.group(1))
                # An assigned op whose OTHER inputs name values this function
                # never defined dies with them (the load-from-nowhere class
                # rides in on assigned lines too).
                rest = line[m.end():]
                inputs = re.findall(r"(?:ptr )?(%v[0-9]+)", rest)
                if any(u not in defined for u in inputs):
                    continue
                body.append(line)
                continue
            m = re.match(r"^  store \S+ (%v[0-9]+), ", line)
            if m and m.group(1) not in defined:
                continue  # a store of a value this function never defined
            m = re.match(r"^  store \S+ \S+, (?:ptr )?(%v[0-9]+)", line)
            if m and m.group(1) not in defined:
                continue  # a store into a pointer this function never defined  # a store of/into a value this function never defined
            m = re.match(r"^  %\w+ = load [\w]+, (?:ptr )?(%v[0-9]+), ", line)
            if m and m.group(1) not in defined:
                continue  # a load from a pointer this function never defined
            # A branch on an undefined condition cannot be kept: route it to
            # the function's dropped block.
            m = re.match(r"^  br i1 (%v[0-9]+), ", line)
            if m and m.group(1) not in defined:
                body.append("  br label %ec3_dropped")
                continue
            body.append(line)
        flush_body()
        return "\n".join(out), ["scoped"]
    for _ in range(8):
        text, dropped = drop_undefined_uses(text)
        if not dropped:
            break
    # The p2i/trunc passes can leave references to values the function
    # never defined: the scoped DCE again, to a fixpoint.
    for _ in range(8):
        text, dropped = drop_undefined_uses(text)
        if not dropped:
            break
    # The dead-use fixpoint, run after the scoped walk: an instruction that
    # names a value the function never defines is dead, and dropping it can
    # kill more. The defined set is collected per function first (forward
    # references are legal SSA), then the users of the undefined go.
    def drop_dead_use_lines(t):
        lines_out = []
        i = 0
        n_lines = len(t.splitlines())
        lines_in = t.splitlines()
        while i < n_lines:
            line = lines_in[i]
            if not line.startswith("define "):
                lines_out.append(line)
                i += 1
                continue
            j = i + 1
            while j < n_lines and not lines_in[j].startswith("}"):
                j += 1
            body = lines_in[i:j + 1]
            defined = set()
            for bl in body:
                m = re.match(r"^  ((?:%v[0-9]+|%sext_[0-9]+)) =", bl)
                if m:
                    defined.add(m.group(1))
            blocks_defined = set()
            for bl in body:
                m = re.match(r"^(b[0-9]+):", bl)
                if m:
                    blocks_defined.add(m.group(1))
            kept = []
            bi = 0
            while bi < len(body):
                bl = body[bi]
                m = re.match(r"^  (%v[0-9]+) =", bl)
                if m:
                    own = m.group(1)
                    refs = set(re.findall(r"(?:ptr )?(%v[0-9]+)", bl))
                    refs.discard(own)
                    if refs and any(r not in defined for r in refs):
                        dropped_now[0] += 1
                        bi += 1
                        continue
                    kept.append(bl)
                    bi += 1
                    continue
                m = re.match(r"^\s*br i1 (%v[0-9]+), label %(b[0-9]+), label %(b[0-9]+)$", bl)
                if m:
                    if m.group(2) not in blocks_defined and m.group(3) in blocks_defined:
                        kept.append("  br label %%%s" % m.group(3))
                    elif m.group(3) not in blocks_defined and m.group(2) in blocks_defined:
                        kept.append("  br label %%%s" % m.group(2))
                    else:
                        kept.append("  br label %ec3_dropped")
                    bi += 1
                    continue
                m = re.match(r"^\s*br label %(b[0-9]+)$", bl)
                if m:
                    if m.group(1) not in blocks_defined:
                        kept.append("  br label %ec3_dropped")
                    else:
                        kept.append(bl)
                    bi += 1
                    continue
                if " phi " in bl:
                    # A phi and its continuation lines: keep the entries whose
                    # predecessor block exists.
                    indent = bl[: len(bl) - len(bl.lstrip())]
                    head_part = bl.split("[", 1)[0].strip()
                    entries = re.findall(r"\[ ([^,\]]+), %(b[0-9]+) \]", bl)
                    k = bi + 1
                    while k < len(body) and re.match(r"^\s*\[ [^,\]]+, %(b[0-9]+) \]", body[k]):
                        entries += re.findall(r"\[ ([^,\]]+), %(b[0-9]+) \]", body[k])
                        k += 1
                    good = [(v, b) for v, b in entries if b in blocks_defined]
                    if good:
                        kept.append(indent + head_part + " " +
                                    ", ".join("[ %s, %%%s ]" % (v, b) for v, b in good))
                    else:
                        dropped_now[0] += 1
                    bi = k
                    continue
                kept.append(bl)
                bi += 1
            lines_out.extend(kept)
            i = j + 1
        return "\n".join(lines_out)

    dropped_now = [1]
    while dropped_now[0]:
        dropped_now[0] = 0
        text = drop_dead_use_lines(text)

    # A second scoped pass after the renumber: the cross-function numbering
    # reuse can leave a store whose source is undefined under the FINAL
    # names; the DCE above ran under the pre-rename ones.
    for _ in range(8):
        text, dropped = drop_undefined_uses(text)
        if not dropped:
            break

    # The raiser's operand types do not always line up: insert a real sext
    # instruction before the consumer (inline casts are constants-only).
    sext_id = [0]
    out_lines = []
    opset = {"add", "sub", "mul", "and", "or", "xor", "shl", "lshr", "ashr"}
    for line in text.split("\n"):
        m = re.match(r"^  %\w+ = (\w+) i32 [^,]+, i8 (%v[0-9]+)$", line)
        if m and m.group(1) in opset:
            src = m.group(2)
            sext_id[0] += 1
            out_lines.append("  %%sext_%d = sext i8 %s to i32" % (sext_id[0], src))
            out_lines.append(re.sub(r", i8 %v[0-9]+$", ", %%sext_%d" % sext_id[0], line))
            continue
        m = re.match(r"^  %\w+ = icmp (\w+) i32 [^,]+, i8 (%v[0-9]+)$", line)
        if m:
            src = m.group(2)
            sext_id[0] += 1
            out_lines.append("  %%sext_%d = sext i8 %s to i32" % (sext_id[0], src))
            out_lines.append(re.sub(r", i8 %v[0-9]+$", ", %%sext_%d" % sext_id[0], line))
            continue
        out_lines.append(line)
    text = "\n".join(out_lines)

    if "%ec3_dropped" in text:
        blocks = []
        out_lines = []
        current_fn = None
        for line in text.split("\n"):
            if line.startswith("define "):
                if current_fn and current_fn.get("needs"):
                    blocks.append(current_fn)
                current_fn = {"label": None, "needs": False}
                out_lines.append(line)
                continue
            if current_fn is not None and line.strip() == "br label %ec3_dropped":
                current_fn["needs"] = True
            if current_fn is not None and line.startswith("}"):
                if current_fn.get("needs"):
                    out_lines.append("")
                    out_lines.append("ec3_dropped:")
                    out_lines.append("  unreachable")
                    out_lines.append("")
                out_lines.append(line)
                current_fn = None
                continue
            out_lines.append(line)
        if current_fn and current_fn.get("needs"):
            out_lines.append("")
            out_lines.append("ec3_dropped:")
            out_lines.append("  unreachable")
            out_lines.append("")
        text = "\n".join(out_lines)

# The raiser emits `and void` markers for dropped ops: the instruction
# goes, its (absent) result was never read.



    # The final type sweep: one source of truth for each value's type (from
    # its defining line), rewriting every use to match. This replaces the
    # per-construct ptr/i32 guessing that fights across runs.
    sweep_n = [0]
    def type_sweep(t):
        lines_t = t.split("\n")
        # pass 1: collect each %name's type per function
        types = {}
        fn = None
        for l in lines_t:
            if l.startswith("define "):
                fn = l
                continue
            m = re.match(r"^  (%[\w.]+) = (getelementptr|inttoptr) ", l)
            if m:
                types[(fn, m.group(1))] = "ptr"
            m2 = re.match(r"^  (%v[0-9]+) = (?:phi|add|sub|mul|and|or|xor|icmp|lshr|shl|trunc) ", l)
            if m2:
                types.setdefault((fn, m2.group(1)), "i32")
        # pass 2: rewrite the ptr-typed operands of integer ops
        out = []
        fn = None
        for l in lines_t:
            if l.startswith("define "):
                fn = l
                out.append(l)
                continue
            m = re.match(r"^(  %[\w.]+ = )([a-z]+)( i32 )(.*)$", l)
            if m and m.group(2) in ("add", "sub", "mul", "and", "or", "xor", "shl", "lshr", "ashr"):
                changed = False
                ops = l.split(", ")
                newops = [ops[0]]
                for o in ops[1:]:
                    om = re.match(r"^(?:ptr )?(%[\w.]+)$", o)
                    if om:
                        name = om.group(1)
                        ty = types.get((fn, name), "i32")
                        if ty == "ptr":
                            newops.append(name)  # the ptrtoint instr below
                            changed = True
                            continue
                        newops.append(name)
                        continue
                    newops.append(o)
                if changed:
                    # The ptr-typed operands: real ptrtoint instructions
                    # before the op (inline constant casts cannot name a
                    # function-local value).
                    seen = set()
                    for o in newops:
                        om = re.match(r"^(?:ptr )?(%[\w.]+)$", o.strip())
                        if om and om.group(1) not in seen:
                            seen.add(om.group(1))
                            ty = types.get((fn, om.group(1)), "i32")
                            if ty == "ptr":
                                out.append("  %%sweep_%d = ptrtoint ptr %s to i32"
                                           % (sweep_n[0], om.group(1)))
                                newops = [o.replace(om.group(1), "%%sweep_%d" % sweep_n[0])
                                          if om.group(1) in o else o for o in newops]
                                sweep_n[0] += 1
                    out.append(", ".join(newops))
                    continue
                out.append(l)
                continue
            out.append(l)
        return "\n".join(out)
    text = type_sweep(text)
    return text

def main() -> int:
    src, dst = sys.argv[1], sys.argv[2]
    with open(src) as f:
        text = f.read()
    fixed = fix(text)
    with open(dst, "w") as f:
        f.write(fixed)
    print("ir_fix: %d -> %d bytes" % (len(text), len(fixed)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
