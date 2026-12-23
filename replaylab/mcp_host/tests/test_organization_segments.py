"""Segment checks have no publication, ABI or apply authority."""
import hashlib
import json

import pytest

from src.shader_workspace import organization_segments as segments
from test_shader_draft_text_edits import draft, write


def _hash(raw):
    return hashlib.sha256(raw).hexdigest()


def test_resume_and_retry_checked_batches(draft, monkeypatch):
    server, fixture, opened, proposal, original = draft
    monkeypatch.setattr(fixture.service, "compile_check",
                        lambda root, text: {"ok": "broken" not in text, "diagnostics": ["bad expression"]})
    canonical = fixture.service.source_path.read_bytes()
    first = write(draft, [{"old_text": "source.x", "new_text": "source.z"}], segment_label="Color")
    assert first["proposalEditing"]["segments"]["savedBatches"] == 1
    saved = proposal.read_bytes()
    progress = proposal.parent / "segment-progress.json"
    record = progress.read_bytes()
    error = write(draft, [{"old_text": "source.y", "new_text": "broken"}],
                  expected_proposal_sha256=first["sha256"])
    assert error["draftPreserved"] and "bad expression" in error["error"]
    assert proposal.read_bytes() == saved and progress.read_bytes() == record
    monkeypatch.setattr(server, "_shader_organization_semantic_context",
                        lambda *a, **kw: {"stage": "fragment"})
    resumed = json.loads(server.begin_shader_workspace_organization(str(fixture.root)))
    assert resumed["organizationId"] == opened["organizationId"]
    assert resumed["proposalSourceSha256"] == first["sha256"]
    assert resumed["proposalEditing"]["segments"]["recent"] == ["Color"]
    second = write(draft, [{"old_text": "source.y", "new_text": "source.w"}],
                   expected_proposal_sha256=first["sha256"], segment_label="Alpha")
    assert second["proposalEditing"]["segments"]["recent"] == ["Color", "Alpha"]
    assert canonical == fixture.service.source_path.read_bytes()
    assert not segments._progress(proposal.parent, opened["baselineSourceSha256"], first["sha256"])
    assert not segments._progress(proposal.parent, "0" * 64, second["sha256"])


@pytest.mark.parametrize("candidate", ["// large\n" * 1000, "x" * 65536], ids=["lines", "bytes"])
def test_preflight_before_large_import(draft, monkeypatch, candidate):
    server, fixture, opened, proposal, original = draft
    monkeypatch.setattr(fixture.service, "compile_check", lambda *a: {"ok": None, "reason": "offline"})
    error = json.loads(server.write_shader_workspace_organization_file(
        str(fixture.root), opened["organizationId"], "proposal", content=candidate))
    assert "expected_proposal_sha256" in error["error"]
    error = json.loads(server.write_shader_workspace_organization_file(
        str(fixture.root), opened["organizationId"], "proposal", content=candidate,
        expected_proposal_sha256=_hash(original)))
    assert error["draftPreserved"] and "offline" in error["error"]
    assert proposal.read_bytes() == original


def test_large_prior_cannot_be_replaced_by_truncated_content(draft, monkeypatch):
    server, fixture, opened, proposal, _ = draft
    prior = b"// baseline\n" * 1000
    proposal.write_bytes(prior)
    monkeypatch.setattr(fixture.service, "compile_check", lambda *a: {"ok": False, "diagnostics": ["cut"]})
    error = json.loads(server.write_shader_workspace_organization_file(
        str(fixture.root), opened["organizationId"], "proposal", content="void main(){",
        expected_proposal_sha256=_hash(prior)))
    assert "cut" in error["error"] and proposal.read_bytes() == prior


def test_segment_concurrent_changes_preserved(draft, monkeypatch):
    _, fixture, _, proposal, _ = draft
    def check(*args):
        proposal.write_bytes(b"manual edit")
        return {"ok": True}
    monkeypatch.setattr(fixture.service, "compile_check", check)
    error = write(draft, [{"old_text": "source.x", "new_text": "source.z"}], segment_label="Base")
    assert "changed before draft write" in error["error"]
    assert proposal.read_bytes() == b"manual edit"


@pytest.mark.parametrize("raw", [b'#include "file"', b'#/**/include "file"',
                                 b'#inclu\\\nde "file"', b'// /*\n#include "file"\n// */'])
def test_glsl_includes_declined_before_compiler(raw):
    with pytest.raises(ValueError, match="include"):
        segments._link(raw, "fragment")


def test_performance_refuses_changed_source(tmp_path):
    folder = tmp_path / "ai/organization-sessions" / ("a" * 32)
    folder.mkdir(parents=True)
    baseline = folder / "baseline.glsl"
    baseline.write_bytes(b"before")
    (tmp_path / "shader.glsl").write_bytes(b"changed")
    (folder / "session.json").write_text(json.dumps({
        "organizationId": folder.name, "state": "completed", "sourceFormat": "glsl",
        "stage": "fragment", "entryPoint": "main", "targetProfile": {"containerFormat": "glsl"},
        "baselineSourcePath": str(baseline), "baselineSourceSha256": _hash(b"before"),
        "sourcePath": "shader.glsl", "finalBinding": {"sourceSha256": _hash(b"after")}}))
    with pytest.raises(ValueError, match="validated snapshots"):
        segments.performance(tmp_path, folder.name, _hash(b"after"))
