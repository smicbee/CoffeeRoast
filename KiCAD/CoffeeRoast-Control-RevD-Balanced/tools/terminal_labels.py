#!/usr/bin/python3
"""Per-pad labels for the bottom-edge field terminals J1-J4 and J6.

Every label sits at the x position of its own pad, on both board sides. A single
string per connector is not allowed: mirrored on B.SilkS it reads in reverse pad
order (GitHub issue #3, item 4).

Run without arguments to rewrite the board, with --check to verify it.
"""
from pathlib import Path
import sys
import pcbnew

BOARD = Path(__file__).resolve().parents[1] / "CoffeeRoast-Control-RevD-Balanced.kicad_pcb"
PAD_LABEL_Y, BACK_TITLE_Y = 59.0, 52.0
NET_LABEL = {
    "+24V_RAW": "24V", "GND": "GND", "FAN_NEG": "FAN-", "GPIO10": "PWM",
    "+3V3": "3V3", "SSR_NEG": "SSR-", "THERMO_PLUS": "TC+", "THERMO_MINUS": "TC-",
}
CONNECTORS = {"J4": "THERMO", "J3": "SSR", "J6": "ESC", "J2": "FAN", "J1": "24V IN"}
# Combined strings of the defective revision.
OBSOLETE = {
    "TC+ TC-", "3V3 SSR-", "24 G P G", "24 FAN-", "24 GND",
    "THERMO TC+ TC-", "SSR 3V3 SSR-", "ESC 24 GND PWM GND", "FAN 24 FAN-", "POWER 24 GND",
}
LAYERS = (pcbnew.F_SilkS, pcbnew.B_SilkS)


def expected(board):
    """Return {(layer, text, x_mm, y_mm)} derived from the pad nets."""
    footprints = {f.GetReference(): f for f in board.GetFootprints()}
    labels = set()
    for ref, title in CONNECTORS.items():
        pads = list(footprints[ref].Pads())
        xs = [pcbnew.ToMM(p.GetPosition().x) for p in pads]
        for pad, x in zip(pads, xs):
            for layer in LAYERS:
                labels.add((layer, NET_LABEL[pad.GetNetname()], round(x, 2), PAD_LABEL_Y))
        labels.add((pcbnew.B_SilkS, title, round((min(xs) + max(xs)) / 2, 2), BACK_TITLE_Y))
    return labels


def silk_texts(board):
    for item in board.GetDrawings():
        if isinstance(item, pcbnew.PCB_TEXT) and item.GetLayer() in LAYERS:
            position = item.GetPosition()
            yield item, (item.GetLayer(), item.GetText(),
                         round(pcbnew.ToMM(position.x), 2), round(pcbnew.ToMM(position.y), 2))


def apply(board):
    wanted = expected(board)
    for item, key in list(silk_texts(board)):
        if key[1] in OBSOLETE or key in wanted:
            board.Delete(item)
    for layer, label, x, y in sorted(wanted):
        text = pcbnew.PCB_TEXT(board)
        text.SetText(label)
        text.SetLayer(layer)
        text.SetPosition(pcbnew.VECTOR2I_MM(x, y))
        text.SetTextSize(pcbnew.VECTOR2I_MM(0.8, 0.8))
        text.SetTextThickness(pcbnew.FromMM(0.12))
        text.SetMirrored(layer == pcbnew.B_SilkS)
        board.Add(text)


def check(board):
    errors = []
    present = [key for _, key in silk_texts(board)]
    for key in expected(board):
        if present.count(key) != 1:
            errors.append(f"missing or duplicate label: {key}")
    for item, key in silk_texts(board):
        if key[1] in OBSOLETE:
            errors.append(f"obsolete combined label: {key}")
        if key[3] == PAD_LABEL_Y and key not in expected(board):
            errors.append(f"label does not match the pad below it: {key}")
        if item.IsMirrored() != (key[0] == pcbnew.B_SilkS):
            errors.append(f"wrong mirror flag: {key}")
    return errors


if __name__ == "__main__":
    board = pcbnew.LoadBoard(str(BOARD))
    if "--check" not in sys.argv:
        apply(board)
        pcbnew.SaveBoard(str(BOARD), board)
        board = pcbnew.LoadBoard(str(BOARD))
    problems = check(board)
    print("\n".join(problems) or f"PASS {len(expected(board))} terminal labels match pad nets")
    raise SystemExit(1 if problems else 0)
