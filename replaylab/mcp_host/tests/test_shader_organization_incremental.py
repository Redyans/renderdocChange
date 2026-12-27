"""Current-source draft continuation without the retired review-round workflow."""

from __future__ import annotations

import os
from pathlib import Path

import pytest

import test_shader_organization as harness
from src.shader_workspace import io as workspace_io


@pytest.fixture
def work():
    case = harness.ShaderOrganizationTests(methodName="runTest")
    case.setUp()
    try:
        yield case
    finally:
        case.tearDown()
        case.doCleanups()


def test_matching_draft_resumes_without_restarting_or_compiling(work):
    opened = work.manager.begin(str(work.root), {"eid": 11384})
    proposal = Path(opened["proposalSourcePath"])
    proposal.write_text("// current draft\n" + work.original.decode("utf-8"), encoding="utf-8")
    work.manager.checkpoint(str(work.root), opened["organizationId"])

    resumed = work.manager.begin(str(work.root), {"eid": 11384})
    assert resumed["organizationId"] == opened["organizationId"]
    assert resumed["proposalSourcePath"] == opened["proposalSourcePath"]
    assert proposal.read_text(encoding="utf-8").startswith("// current draft")
    assert work.service.revision == 0


def test_deep_portable_draft_can_be_created_checkpointed_and_resumed(work):
    # A 214-character session folder produces a valid 235-character baseline
    # but a 273-character atomic temporary in a portable Windows install.
    prefix = Path(work.temporary.name) / "游戏快照"
    suffix = Path("workspaces", "shaders", "p677")
    session = prefix / suffix / "ai" / "organization-sessions" / ("a" * 32)
    padding = 214 - len(str(session)) - 1
    if padding < 1:
        pytest.skip("system temporary directory too long for this boundary case")
    work.root = prefix / ("s" * padding) / suffix
    work.root.mkdir(parents=True)
    work.service = harness._FakeWorkspaceService(work.root, work.original)

    opened = work.manager.begin(str(work.root), {"eid": 677})
    proposal = Path(opened["proposalSourcePath"])
    assert proposal.is_relative_to(work.root.resolve())
    assert proposal.read_bytes() == work.original
    work.manager.checkpoint(str(work.root), opened["organizationId"])
    resumed = work.manager.begin(str(work.root), {"eid": 677})
    assert resumed["organizationId"] == opened["organizationId"]
    assert not list(proposal.parent.glob(".*.tmp-*"))


@pytest.mark.skipif(os.name != "nt", reason="Windows path syntax")
def test_extended_workspace_io_handles_unc_and_utf16_limit():
    short = Path("C:/") / ("a" * 125) / ("b" * 130)
    assert len(str(short)) == 259
    assert workspace_io._atomic_temporary_path(short) == short
    long = short.with_name("b" * 129 + "\U0001f3a8")
    assert len(str(long)) == 259
    extended = workspace_io._atomic_temporary_path(long)
    assert str(extended) == "\\\\?\\" + str(long)
    assert workspace_io._atomic_temporary_path(extended) == extended
    unc = Path(r"\\server\share") / ("a" * 130) / ("b" * 130)
    assert str(workspace_io._atomic_temporary_path(unc)) == "\\\\?\\UNC\\" + str(unc)[2:]


def test_long_staging_cleanup_keeps_previous_baseline(work, monkeypatch):
    root = Path(work.temporary.name)
    if len(str(root)) >= 213:
        pytest.skip("system temporary directory too long for this boundary case")
    folder = root / ("s" * (213 - len(str(root))))
    folder.mkdir()
    baseline = folder / "baseline-source.glsl"
    baseline.write_bytes(b"previous")

    def fail_replace(temporary, destination):
        assert temporary.name.startswith(".baseline-source.glsl.tmp-")
        assert temporary.read_bytes() == b"new"
        assert destination == baseline
        raise OSError("replace failed")

    monkeypatch.setattr(workspace_io, "_replace_with_retry", fail_replace)
    with pytest.raises(OSError, match="replace failed"):
        workspace_io.atomic_write_bytes(baseline, b"new")
    assert baseline.read_bytes() == b"previous"
    assert list(folder.iterdir()) == [baseline]


def test_old_budget_file_does_not_control_new_draft(work):
    ai_dir = work.root / "ai"
    ai_dir.mkdir(exist_ok=True)
    (ai_dir / "organization-rounds.json").write_text("{broken legacy budget", encoding="utf-8")
    opened = work.manager.begin(str(work.root), {"eid": 11384})
    assert opened["organizationId"]
    assert "review" not in opened
    assert not hasattr(work.manager, "review")
    assert (ai_dir / "organization-rounds.json").read_text(encoding="utf-8") == "{broken legacy budget"


def test_finalized_source_can_start_a_new_independent_draft(work):
    opened = work.manager.begin(str(work.root), {"eid": 11384})
    Path(opened["proposalSourcePath"]).write_text(
        "// first pass\n" + work.original.decode("utf-8"), encoding="utf-8"
    )
    finished = work.manager.finish_draft(str(work.root), opened["organizationId"])
    assert finished["ok"] is True
    assert finished["wholeSourceValidated"] is True

    next_draft = work.manager.begin(str(work.root), {"eid": 11384})
    assert next_draft["organizationId"] != opened["organizationId"]
    assert next_draft["baselineSourceSha256"] == finished["finalBinding"]["sourceSha256"]
    assert Path(next_draft["proposalSourcePath"]).read_bytes() == work.service.source_path.read_bytes()
    assert next_draft["baselineCompiledAndAbiValidated"] is False
