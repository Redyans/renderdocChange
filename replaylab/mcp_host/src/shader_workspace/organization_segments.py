"""Checked incremental organization edits. Progress is advisory, never acceptance."""
from __future__ import annotations

import hashlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from ..shader_organization_review import _read_bytes, _regular_path
from .io import atomic_write_bytes, atomic_write_json, read_json_object

_LIMIT = 4 * 1024 * 1024
_STAGES = {"vertex": "vert", "fragment": "frag", "compute": "comp",
           "geometry": "geom", "tess_control": "tesc", "tess_evaluation": "tese"}
_PROGRESS = "segment-progress.json"


def _installation():
    # Resolve tools from the installed host only, never the capture or the job.
    return Path(sys.executable).resolve().parent.parent


def _large(raw):
    return len(raw) >= 65536 or raw.count(b"\n") + int(not raw.endswith(b"\n")) >= 1000


def _safe_target(folder, name):
    target = folder / name
    if target.is_symlink() or (hasattr(target, "is_junction") and target.is_junction()):
        raise ValueError("Organization artifact is redirected")
    return target


def _progress(folder, baseline, sha):
    try:
        record = read_json_object(_safe_target(folder, _PROGRESS), 65536, "segment progress")
        if (record.get("organizationId") == folder.name and record.get("baselineSha256") == baseline
                and record.get("proposalSha256") == sha and type(record.get("count")) is int
                and 0 < record["count"] < 1000000 and isinstance(record.get("recent"), list)
                and all(isinstance(s, str) and len(s) <= 80 for s in record["recent"])):
            return record
    except (OSError, ValueError, RuntimeError):
        pass
    return {}


def describe(root, proposal, baseline_sha, current_sha, baseline_path):
    proposal = _regular_path(root, str(proposal))
    folder = proposal.parent
    state = _progress(folder, baseline_sha, current_sha)
    _, baseline = _read_bytes(root, str(baseline_path), _LIMIT)
    _, current = _read_bytes(root, str(proposal), _LIMIT)
    if (hashlib.sha256(current).hexdigest() != current_sha
            or hashlib.sha256(baseline).hexdigest() != baseline_sha):
        raise ValueError("Source changed during progress lookup")
    if _large(baseline) or _large(current) or state:
        return summary(state, current)


def summary(state, raw):
    return {"mode": "checked", "lines": raw.count(b"\n") + int(not raw.endswith(b"\n")),
            "savedBatches": state.get("count", 0), "recent": state.get("recent", [])[-3:],
            "lastCheck": state.get("compiler", "") if state.get("compiler") in
                         {"glslang-link", "workspace-compiler"} else "",
            "nextAction": "Read current proposal. Save each related group with segment_label and expected_proposal_sha256. Fix rejected changes before retry."}


def _standalone(raw):
    joined = re.sub(rb"\\(?:\r\n?|\n)", b"", raw)
    joined = re.sub(rb"//[^\r\n]*|/\*.*?\*/", b" ", joined, flags=re.S)
    if re.search(rb"#\s*include|GL_GOOGLE_include_directive|GL_ARB_shading_language_include", joined):
        raise ValueError("Segment preflight requires standalone GLSL without file includes")


def _link(raw, stage):
    _standalone(raw)
    tool = _installation() / "replaylab/tools/glslang.exe"
    if not tool.is_file() or stage not in _STAGES:
        raise ValueError("Bundled GLSL compiler or requested stage unavailable")
    with tempfile.TemporaryDirectory(prefix="bread-segment-") as temp:
        path = Path(temp) / ("proposal." + _STAGES[stage])
        path.write_bytes(raw)
        # Linking also detects missing main and called but undefined functions.
        with (path.parent / "compile.log").open("w+b") as output:
            result = subprocess.run([str(tool), "-S", _STAGES[stage], "-l", path.name],
                                    cwd=temp, timeout=15, stdout=output, stderr=subprocess.STDOUT,
                                    creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            if result.returncode:
                output.seek(0)
                raise ValueError(output.read(1600).decode("utf-8", "replace").strip()
                                 or "GLSL compile/link failed")


def verify(service, root, session, proposal, previous, data, label, expected):
    folder = proposal.parent
    baseline_sha = session["baselineSourceSha256"]
    _, baseline = _read_bytes(root, session["baselineSourcePath"], _LIMIT)
    _, prior = _read_bytes(root, str(proposal), _LIMIT)
    if hashlib.sha256(baseline).hexdigest() != baseline_sha:
        raise ValueError("Organization baseline changed")
    if hashlib.sha256(prior).hexdigest() != previous:
        raise ValueError("proposal changed before draft write")
    state = _progress(folder, baseline_sha, previous)
    if not (label or state or _large(baseline) or _large(prior) or _large(data)):
        return None
    if not expected:
        raise ValueError("Checked segments require expected_proposal_sha256")
    if not label:
        label = "Batch %d" % (state.get("count", 0) + 1)
    if data == prior:
        raise ValueError("No segment change. Continue from the current proposal hash.")
    if (session.get("sourceFormat") == "glsl"
            and (session.get("targetProfile") or {}).get("containerFormat") == "glsl"):
        _link(data, session["stage"])
        compiler = "glslang-link"
    else:
        check = service.compile_check(str(root), data.decode("utf-8"))
        if check.get("ok") is not True:
            raise ValueError(str(check.get("diagnostics") or check.get("reason")
                                 or "Workspace compiler unavailable")[:1600])
        compiler = "workspace-compiler"
    return {"organizationId": session["organizationId"], "baselineSha256": baseline_sha,
            "proposalSha256": hashlib.sha256(data).hexdigest(), "compiler": compiler,
            "count": state.get("count", 0) + 1, "recent": (state.get("recent", []) + [label])[-16:]}


def save_progress(root, proposal, state):
    folder = _regular_path(root, str(proposal)).parent
    if folder.name != state["organizationId"]:
        raise ValueError("Unexpected session directory")
    atomic_write_json(_safe_target(folder, _PROGRESS), state)


def performance(root, organization_id, final_sha):
    """Analyze copies of the accepted bytes. Never publish or apply a shader."""
    if not re.fullmatch(r"[a-f0-9]{32}", organization_id):
        raise ValueError("Invalid organization ID")
    root = Path(root).resolve(strict=True)
    session_path = _regular_path(root, "ai/organization-sessions/%s/session.json" % organization_id)
    folder = session_path.parent
    session = read_json_object(session_path, 2 * 1024 * 1024, "organization session")
    if session.get("organizationId") != organization_id or session.get("state") != "completed":
        raise ValueError("Organization is not complete")
    if (session.get("sourceFormat") != "glsl" or session.get("stage") not in
            {"vertex", "fragment", "compute"} or session.get("entryPoint") != "main"
            or (session.get("targetProfile") or {}).get("containerFormat") != "glsl"):
        return {"status": "unavailable", "reason": "Only standalone OpenGL GLSL is comparable"}
    before_path, before = _read_bytes(root, session["baselineSourcePath"], _LIMIT)
    _, after = _read_bytes(root, session["sourcePath"], _LIMIT)
    if (before_path.parent != folder or hashlib.sha256(before).hexdigest() != session["baselineSourceSha256"]
            or hashlib.sha256(after).hexdigest() != final_sha
            or (session.get("finalBinding") or {}).get("sourceSha256") != final_sha):
        raise ValueError("Performance input differs from validated snapshots")
    _standalone(before)
    _standalone(after)
    exe = _installation() / "BreadFrames.exe"
    if not exe.is_file():
        raise ValueError("BreadFrames is unavailable")
    with tempfile.TemporaryDirectory(prefix="bread-performance-") as temp:
        scratch = Path(temp)
        job = scratch / "job.json"
        (scratch / "before.glsl").write_bytes(before)
        (scratch / "after.glsl").write_bytes(after)
        atomic_write_json(job, {"before": "before.glsl", "after": "after.glsl",
                                "language": "glsl", "stage": session["stage"], "out": "report"})
        subprocess.run([str(exe), "--organization-performance", str(job)], cwd=temp, check=True,
                       timeout=65, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        report = scratch / "report"
        data = read_json_object(report / "performance.json", _LIMIT, "performance report")
        if (data["before"]["sha256"] != session["baselineSourceSha256"]
                or data["after"]["sha256"] != final_sha):
            raise ValueError("Performance report input hash mismatch")
        for name in ("performance.md", "performance.json"):
            _, raw = _read_bytes(report, name, _LIMIT)
            atomic_write_bytes(_safe_target(folder, name), raw)
        return {"status": data["status"], "staticOnly": True,
                "functionOps": data["instructions"].get("functionOps"),
                "maliVariants": len(data["mali"]), "report": str(folder / "performance.md"),
                "json": str(folder / "performance.json")}
