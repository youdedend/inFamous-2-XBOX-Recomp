"""find_spu_functions.collect_duff_targets: computed branches through a PC-getter
(`brsl $rX, .+4` [+ `ai $rX, $rX, K`]) -- the unconditional `bi` (Duff ladder)
and the conditional forms (biz/binz/bihz/bihnz: seed link+K only).

Synthetic code assembled from the ISA encodings below.

    python -m unittest test_find_spu_functions_getter
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from find_spu_functions import collect_duff_targets  # noqa: E402
from spu_disasm import disassemble_spu  # noqa: E402

BASE = 0x1000


def brsl(rt, words):            # RI16, op9 0x066
    return (0x066 << 23) | ((words & 0xFFFF) << 7) | rt


def ai(rt, ra, imm):            # RI10, op8 0x1C
    return (0x1C << 24) | ((imm & 0x3FF) << 14) | (ra << 7) | rt


def bi_family(op11, cond, ra, e=False):   # RR: bi 0x1A8 / biz 0x128 / binz 0x129 / bihz 0x12A / bihnz 0x12B
    return (op11 << 21) | ((1 << 18) if e else 0) | (ra << 7) | cond


NOP = (0x201 << 21) | 0x7F      # nop $r127
RET = bi_family(0x1A8, 0, 0)    # bi $r0


def lift_targets(words):
    code = b"".join(w.to_bytes(4, "big") for w in words)
    insns = disassemble_spu(code, BASE)
    return collect_duff_targets(insns, BASE, BASE + len(code))


class GetterBranchTargets(unittest.TestCase):
    def test_conditional_interrupt_window(self):
        # 0x1004: brsl $r5,.+4 / ai $r5,$r5,8 / bihze $r7,$r5 / 0x1010: ...
        words = [NOP, brsl(5, 1), ai(5, 5, 8), bi_family(0x12A, 7, 5, e=True),
                 NOP, NOP, RET]
        self.assertEqual(lift_targets(words), {0x1010})

    def test_every_conditional_form(self):
        for op in (0x128, 0x129, 0x12A, 0x12B):
            words = [brsl(9, 1), ai(9, 9, 12), NOP, bi_family(op, 3, 9), NOP, NOP, RET]
            self.assertEqual(lift_targets(words), {0x1010}, hex(op))

    def test_conditional_return_is_not_seeded(self):
        words = [brsl(9, 1), ai(9, 9, 8), bi_family(0x128, 3, 0), NOP, RET]
        self.assertEqual(lift_targets(words), set())

    def test_unconditional_keeps_the_ladder(self):
        words = [brsl(8, 1), ai(8, 8, 8), bi_family(0x1A8, 0, 8)] + [NOP] * 20 + [RET]
        t = lift_targets(words)
        self.assertIn(0x100C, t)
        self.assertIn(0x100C + 64, t)


if __name__ == "__main__":
    unittest.main()
