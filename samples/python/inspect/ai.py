"""ai.py - process C of the Inspect demo (samples/inspect.md): the Python AI service, in the
chain A (C# UI) -> B (C# service) -> C -> D (C++ motion).

    python ai.py [endpoint]            default tcp://127.0.0.1:0

Prints "listening on <endpoint>" once it accepts calls; stops when its input closes.

    map Detect(image)       finds the defects in an image and has D mark them (an async def
                            handler): {"defects": [...], "code": what D's MarkDefects returned,
                            0 without defects}. The image name picks what happens, for the
                            demo's scenarios:
        "board-ok"          no defects
        "board-scratch"     two scratches
        "slow-motion"       one defect of kind "slow": D's move takes 5 s
        "slow-ai"           detecting takes 5 s (the asyncio task is cancelled with its chain)
        "no-model"          fails with "model not loaded"
        "callback"          asks the caller back for its threshold (B: Threshold)
        "loop"              asks B to inspect the image again: B -> C -> B -> ... until the
                            hop limit stops the chain
    Configure(service, motion)  the endpoints of B (for "callback" and "loop") and D
    map LastChain()         the image, trace, hop and whether the last Detect saw a cancel
"""

from __future__ import annotations

import asyncio
import sys
import threading

import icpservice as icp

_service: str | None = None   # B, set by Configure
_motion: str | None = None    # D, set by Configure
_last = {"what": "", "trace": "", "hop": -1, "cancelled": False}
_lock = threading.Lock()


def _remember(image: str, cancelled: bool) -> None:
    chain = icp.current_chain()
    with _lock:
        _last.update(what=image, trace=chain.trace if chain else "", hop=chain.hop if chain else -1,
                     cancelled=cancelled)


def _defect(x: float, y: float, kind: str, score: float) -> dict:
    return {"x": x, "y": y, "kind": kind, "score": score}


async def detect(image: str) -> dict:
    defects = await _find(image)
    code = await icp.acall(_motion, "MarkDefects", defects) if defects else 0   # hop 2: D, in C++
    return {"defects": defects, "code": code}


async def _find(image: str) -> list:
    _remember(image, False)
    if image == "no-model":
        raise RuntimeError("model not loaded")
    if image == "slow-ai":
        try:
            await asyncio.sleep(5)   # the chain's cancel (deadline, caller) cancels this task
        except asyncio.CancelledError:
            _remember(image, True)
            raise
    if image == "callback":   # a call back into the caller, while its Inspect waits for us
        threshold = await icp.acall(_service, "Threshold")
        return [_defect(10.0, 20.0, "scratch", 0.9)] if threshold < 0.9 else []
    if image == "loop":       # B inspects again, which calls us again ... (hop limit)
        return (await icp.acall(_service, "Inspect", "loop"))["defects"]
    if image == "board-scratch":
        return [_defect(12.5, 40.0, "scratch", 0.93), _defect(80.0, 15.5, "scratch", 0.71)]
    if image == "slow-motion":
        return [_defect(5.0, 5.0, "slow", 0.99)]
    return []


def configure(service: str, motion: str) -> None:
    global _service, _motion
    _service, _motion = service, motion


def last_chain() -> dict:
    with _lock:
        return dict(_last)


def main() -> int:
    endpoint = sys.argv[1] if len(sys.argv) > 1 else "tcp://127.0.0.1:0"
    with icp.Server(endpoint) as server:
        server.register("Detect", detect)
        server.register("Configure", configure)
        server.register("LastChain", last_chain)
        server.start(4)
        print(f"listening on {server.endpoint}", flush=True)
        sys.stdin.readline()   # Enter or end of input stops the server
    return 0


if __name__ == "__main__":
    sys.exit(main())
