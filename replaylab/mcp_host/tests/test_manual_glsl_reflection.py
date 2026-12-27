"""Real catalog shapes for a missing GL ABI and named native reflection checks."""
import json
from types import SimpleNamespace as NS

import pytest

from src import shader_manual_edit
from src.shader_workspace.catalog import list_exact_shader_family_uses
from src.shader_workspace.errors import CatalogValidationError
from tests.test_bridge_manual_shader_edit import case, manual
from tests.test_native_glsl_workspace import glsl_fixture
from tests.test_spirv_workspace import spirv_workspace_fixture
from tests.test_shader_manual_apply import fixture


def test_incomplete_gl_catalog_anchor_still_requires_checked_glsl_and_original_bytes(
        monkeypatch, tmp_path, glsl_fixture):
    f = glsl_fixture
    catalog = f["catalog"]
    record = catalog["shaders"][0]
    record.update(interfaceComplete=False, constantBlocks=[
        dict(name="$Globals", bufferBacked=False, byteSize=0, layoutCompleteness="ambiguous")])
    f["catalogPath"].write_text(json.dumps(catalog), encoding="utf8")
    service, root = f["service"], f["root"] / "native-incomplete"
    service.create(f["catalogPath"], f["key"], root)
    (root / "source/shader.glsl").write_bytes(f["blob"] + b"// updated\n")
    compiled = service.compile_for_live_edit(root)
    status = service.status(root)
    assert status["baseline"]["abiStatus"] == "unavailable"
    with pytest.raises(CatalogValidationError, match="no complete compiled ABI"):
        list_exact_shader_family_uses(f["catalogPath"], record["shaderKey"])
    test = fixture(monkeypatch, tmp_path, "opengl", "glsl")
    host = test.host
    host.list_exact_shader_family_uses = list_exact_shader_family_uses
    host._shader_workspace_service = lambda: service
    binding = service.manual_candidate_apply_request(root)["binding"]
    host._require_shader_candidate_binding = lambda *args: binding["sourceSha256"]

    def invoke(method, params, timeout):
        assert params["event_id"] == 71
        assert params["abi_validation_mode"] == "manual-glsl-reflection"
        assert params["expected_original_resource_id"] == record["resourceId"]
        assert params["expected_original_sha256"] == record["rawSha256"]
        value = test.native(method, dict(params, abi_validation_mode="manual-fast"), timeout)
        value.update(binding, originalResourceId=record["resourceId"], originalRawSha256=record["rawSha256"],
                     anchorEventId=71, glslBindingsChecked=True, checkedDerivedPipelineRebuild=True)
        return value

    host.ipc.call.side_effect = invoke
    result = shader_manual_edit.apply_manual_candidate(
        host, str(root), compiled["revision"], compiled["rawSha256"])
    assert result["applied"] and result["replacement"]["glslBindingsChecked"]
    assert not result["validation"]["replayAbiValidated"]
    assert service.status(root)["baseline"]["abiStatus"] == "unavailable"
    (f["catalogPath"].parent / record["rawPath"]).write_bytes(b"tampered")
    with pytest.raises(CatalogValidationError):
        shader_manual_edit._anchor_event(host, status, "d" * 32)


def glsl(raw, name="Tint", width=4, location=17):
    def variable(field_name, components, offset):
        return NS(name=field_name, byteOffset=offset, type=NS(name="vec4", columns=components,
                  rows=1, elements=1, baseType="VarType.Float", members=[]))
    return NS(stage="Pixel", entryPoint="main", encoding="GLSL", rawBytes=raw,
              constantBlocks=[
                  NS(name="PerDraw", fixedBindNumber=0, byteSize=16, bufferBacked=True,
                     variables=[variable("Origin", 4, 0)]),
                  NS(name="PerMaterial", fixedBindNumber=0, byteSize=32, bufferBacked=True,
                     variables=[variable("Color", 4, 16)]),
                  NS(name="$Globals", fixedBindNumber=0, byteSize=0, bufferBacked=False,
                     variables=[variable(name, width, location)])],
              inputSignature=[], outputSignature=[], samplers=[],
              readOnlyResources=[NS(name="BaseTex", fixedBindNumber=0, isTexture=True),
                                 NS(name="MaskTex", fixedBindNumber=0, isTexture=True)],
              readWriteResources=[])


@pytest.mark.parametrize("change", ["compatible", "uniform", "name", "sampler", "ubo", "encoding", "ambiguous"])
def test_manual_glsl_virtual_globals_and_repeated_binding_zero(case, change):
    bridge, ctrl, params = manual(case, "OpenGL", "glsl")
    params["abi_validation_mode"] = "manual-glsl-reflection"
    baseline = glsl(ctrl.original)
    candidate = glsl(case.candidate.read_bytes(), location=29)
    if change == "uniform":
        candidate.constantBlocks[-1].variables[0].type.columns = 3
    if change == "name":
        candidate.constantBlocks[-1].variables[0].name = "NewUniform"
    if change == "sampler":
        candidate.readOnlyResources[0].name = "NewSampler"
    if change == "ubo":
        candidate.constantBlocks[1].byteSize = 64
    if change == "ambiguous":
        candidate.constantBlocks[1].variables[0].byteOffset = 32
    if change == "encoding":
        candidate.encoding = "DXIL"
    ctrl.GetShader = lambda pipeline, shader, entry: baseline if int(shader) == 77 else candidate
    if change == "compatible":
        result = bridge._apply_shader_candidate_shared_resource(params)
        assert result["glslBindingsChecked"] and result["checkedDerivedPipelineRebuild"]
        assert result["manualEdit"] and not result["replayAbiValidated"]
        assert "restoreValidationReceipt" not in result
        assert ctrl.replacements == {77: 100}
        again = bridge._apply_shader_candidate_shared_resource(params)
        assert again["idempotent"] and again["glslBindingsChecked"]
    else:
        with pytest.raises(RuntimeError):
            bridge._apply_shader_candidate_shared_resource(params)
        assert not ctrl.replacements
        assert ("free", 100) in ctrl.calls
        assert not any(c[0] == "replace" for c in ctrl.calls)
