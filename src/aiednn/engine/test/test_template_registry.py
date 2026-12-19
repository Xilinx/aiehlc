###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The AIEDNN template registry (src/aiednn/engine/gen/template_registry.py): the scanner and its errors, the
`when` evaluator, and the rules that keep the description files honest -- a table family's file agrees with the
hand-written tables field by field, a kernel template's parameters are the ones of its source, every `__global__`
kernel source below src/aiednn is named by a description file, a measured number is written in the file it quotes."""
import json
import pathlib
import re
import sys

import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
GEN = REPO / "src" / "aiednn" / "engine" / "gen"
sys.path.insert(0, str(GEN))
import net_gen2  # noqa: E402
import net_gen3  # noqa: E402
import net_json  # noqa: E402
import net_plan_rules  # noqa: E402
import template_registry as tr  # noqa: E402

NETWORKS = ("app/kernelonly/yolo/gen/yolo26m.net.json", "app/kernelonly/multicampose/gen/yolo26n_pose.net.json",
            "app/kernelonly/multicampose/gen/hrnet_w32_128.net.json", "app/kernelonly/resnet18/gen/r18.net.json",
            "app/kernelonly/resnet50/gen/r50.net.json")
# FAMILIES entries without a description file, each with the reason
NOT_DESCRIBED = {
    "inst_s2q": "its kernel and test (s2qh_walk_r2_kernel.cc, s2qh_walk_r2_test.cc) are not in the tree: an "
                "untracked input of the yolo application (engine_paths.find resolves them to app/kernelonly/yolo/gen)",
}
# `__global__` kernel sources below src/aiednn that no description file has to name (tests, per-site examples):
# path relative to src/aiednn -> the reason. Empty today: every such source is a template or a family kernel.
KERNEL_ALLOW = {}


# the templates of the tree that are registered by their description file (test_matmul_flow.py: gemm_engine;
# test_decode_flow.py: decode_engine)
SCANNED = ["decode_engine", "gemm_engine"]


def family_doc(name="fx_pool", **over):
    doc = {"schema": 1, "name": name, "kind": "family", "registered": "scan",
           "serves": [{"class": "pool", "when": ["cb % 16 == 0", "s == 1"]}],
           "files": {"kernel": f"{name}_kernel.cc", "test": f"{name}_test.cc"},
           "gen": {"test_only": "FX_(N|COL0)", "count_define": "FX_N"}, "doc": "A fixture family."}
    doc.update(over)
    return doc


def put(root, doc, sub="", sources=True, filename=None):
    """Write a description file (and empty source files for the names it lists) below root."""
    d = pathlib.Path(root) / sub
    d.mkdir(parents=True, exist_ok=True)
    if sources:
        for v in doc.get("files", {}).values():
            for n in (v if isinstance(v, list) else [v]):
                (d / n).write_text("// fixture\n")
    path = d / (filename or doc.get("name", "x") + tr.SUFFIX)
    path.write_text(json.dumps(doc, indent=1) + "\n")
    return path


@pytest.fixture(scope="module")
def records():
    return {r["name"]: r for r in tr.scan(tr.default_roots())}


# ---------------------------------------------------------------------------------------------- scanner -------------
def test_scan_returns_the_records_of_a_root(tmp_path):
    put(tmp_path, family_doc("fx_pool"), "a")
    put(tmp_path, family_doc("fx_up", serves=[{"class": "upsample"}], priority=3), "b/c")
    recs = tr.scan([tmp_path])
    assert [r["name"] for r in recs] == ["fx_pool", "fx_up"]
    pool, up = recs
    assert pool["kind"] == "family" and pool["registered"] == "scan" and pool["table"] is None
    assert pool["serves"] == [{"class": "pool", "when": ["cb % 16 == 0", "s == 1"]}]
    assert pool["gen"]["count_define"] == "FX_N" and pool["gen"]["env"] == {} and pool["member"] is None
    assert pool["paths"]["kernel"] == str(tmp_path / "a" / "fx_pool_kernel.cc")
    assert up["priority"] == 3 and up["serves"] == [{"class": "upsample", "when": []}]


def test_scan_of_an_empty_root_is_empty(tmp_path):
    assert tr.scan([tmp_path]) == []


@pytest.mark.parametrize("change, text", [
    (dict(colour="red"), "unknown key 'colour'"),
    (dict(schema=2), "schema 2 is not 1"),
    (dict(kind="macro"), "kind 'macro'"),
    (dict(registered="maybe"), "registered 'maybe'"),
    (dict(serves=[{"class": "pool", "when": ["planes % 16 == 0"]}]), "'planes' is not a layer fact"),
    (dict(serves=[{"class": "pool", "when": ["__import__('os').system('true')"]}]), "bad condition"),
    (dict(serves=[{"class": "pool", "wen": []}]), "unknown key 'wen'"),
    (dict(serves=[]), "serves no class"),
    (dict(gen={"test_only": "FX_N"}), "gen.count_define"),
    (dict(gen={"count_define": "FX_N"}), "gen.test_only"),
    (dict(gen={"count_define": "FX_N", "test_only": "FX_(N"}), "not a regular expression"),
    (dict(gen={"count_define": "FX_N", "test_only": "FX_N", "speed": 1}), "unknown key 'speed'"),
    (dict(table="net_gen2"), "`table` belongs to a template with registered = table"),
    (dict(priority="high"), "priority must be int"),
    (dict(doc=" "), "doc is empty"),
    (dict(params=[]), "belong to a kernel template"),
    (dict(perf=[{"what": "x", "value": "1 ms"}]), "perf has no 'source'"),
])
def test_a_bad_description_is_an_error_that_names_the_file(tmp_path, change, text):
    path = put(tmp_path, family_doc(**change))
    with pytest.raises(tr.RegistryError) as ex:
        tr.scan([tmp_path])
    assert str(ex.value).startswith(str(path) + ":") and text in str(ex.value)


def test_a_missing_source_file_is_an_error(tmp_path):
    path = put(tmp_path, family_doc(), sources=False)
    with pytest.raises(tr.RegistryError, match="fx_pool_kernel.cc' does not exist") as ex:
        tr.scan([tmp_path])
    assert str(ex.value).startswith(str(path) + ":")


def test_a_missing_required_key_is_an_error(tmp_path):
    doc = family_doc()
    del doc["doc"]
    put(tmp_path, doc)
    with pytest.raises(tr.RegistryError, match="has no 'doc'"):
        tr.scan([tmp_path])


def test_a_duplicate_name_is_an_error_that_names_both_files(tmp_path):
    first = put(tmp_path, family_doc(), "a")
    second = put(tmp_path, family_doc(), "b")
    with pytest.raises(tr.RegistryError) as ex:
        tr.scan([tmp_path])
    assert str(first) in str(ex.value) and str(second) in str(ex.value) and "already described" in str(ex.value)


def test_the_file_is_named_after_the_template(tmp_path):
    put(tmp_path, family_doc(), filename="other" + tr.SUFFIX)
    with pytest.raises(tr.RegistryError, match="must be named fx_pool.template.json"):
        tr.scan([tmp_path])


def test_a_file_that_is_not_json_is_an_error(tmp_path):
    (tmp_path / ("fx" + tr.SUFFIX)).write_text('{"schema": 1, // a comment\n}')
    with pytest.raises(tr.RegistryError, match="not readable as JSON"):
        tr.scan([tmp_path])


def test_a_root_that_is_no_directory_is_an_error(tmp_path):
    with pytest.raises(tr.RegistryError, match="not a directory"):
        tr.scan([tmp_path / "missing"])


KERNEL_SRC = """// a fixture template
template <int ROWS, int CW = 4, int WCF = (ROWS / 4) * CW>
__global__ void fx_copy(aie::port<input_window_int32 *, aie::IFM, aie::shape<ROWS, CW>> a) {}
__global__ void fx_plain(aie::port<input_window_int32 *> a) {}
"""


def kernel_doc(**over):
    doc = {"schema": 1, "name": "fx_copy", "kind": "kernel", "registered": "table", "files": {"kernel": "fx.cc"},
           "params": [{"name": "ROWS", "type": "int", "doc": "rows"}, {"name": "CW", "type": "int", "default": "4"},
                      {"name": "WCF", "type": "int", "default": "(ROWS / 4) * CW"}],
           "variants_of": [{"function": "fx_plain", "params": []}], "doc": "A fixture kernel template."}
    doc.update(over)
    return doc


def test_a_kernel_template_is_checked_against_its_source(tmp_path):
    put(tmp_path, kernel_doc(), sources=False)
    (tmp_path / "fx.cc").write_text(KERNEL_SRC)
    rec, = tr.scan([tmp_path])
    assert rec["function"] == "fx_copy" and rec["table"] == "none" and rec["gen"] is None
    assert [p["name"] for p in rec["params"]] == ["ROWS", "CW", "WCF"]


@pytest.mark.parametrize("change, text", [
    (dict(params=[{"name": "ROWS", "type": "int"}]), "are not the template parameters of the source"),
    (dict(function="fx_other"), "defines no __global__ kernel 'fx_other'"),
    (dict(variants_of=[]), "also defines the kernel 'fx_plain'"),
    (dict(gen={}), "belong to a family"),
])
def test_a_kernel_template_that_drifted_from_its_source_is_an_error(tmp_path, change, text):
    put(tmp_path, kernel_doc(**change), sources=False)
    (tmp_path / "fx.cc").write_text(KERNEL_SRC)
    with pytest.raises(tr.RegistryError, match=re.escape(text)):
        tr.scan([tmp_path])


# ---------------------------------------------------------------------------------------------- when ----------------
FACTS = dict(op="conv", k=3, s=1, cin=256, cout=128, nr=20, w=20, ho=20, wo=20, cb=32, co=16, act=1, add=False,
             whole=True)


@pytest.mark.parametrize("expr, value", [
    ("cb % 16 == 0", True), ("s == 2", False), ("cin == 256 and (w == 40 or w == 20)", True),
    ("cin == 512 or cout == 128", True), ("nr == w", True), ("8 <= w < 20", False), ("add == 0", True),
    ("whole == 1 and act != 0", True), ("cb % 16 == 0 and s == 1 or k > 3", True), ("cout % cb != 0", False),
])
def test_when_evaluates_over_the_layer_facts(expr, value):
    assert tr.when_eval(expr, FACTS) is value


@pytest.mark.parametrize("expr", [
    "", "w", "w + 1 == 21", "w * 2 == 40", "not add", "w == 20.0", "op == 'conv'", "planes == 4", "w if s else k",
    "__import__('os')", "w.real == 20", "[w] == [20]", "(w == 20) == 1", "w % (s == 1) == 0", "w == 20;k == 3",
    "lambda: 1", "w is 20", "w in (20, 40)", "-w < 0", "w ** 2 > 3", "w // 2 == 10",
])
def test_when_accepts_nothing_but_the_small_language(expr):
    with pytest.raises(ValueError):
        tr.when_parse(expr)


def test_when_modulo_by_zero_is_an_error():
    with pytest.raises(ValueError, match="modulo by zero"):
        tr.when_eval("w % add == 0", FACTS)


def test_the_fact_names_are_the_planner_facts():
    layer = net_json.load(str(REPO / NETWORKS[0])).layers[0]
    assert set(tr.FACT_NAMES) == set(net_plan_rules.facts(layer)) - {"op"}


# ---------------------------------------------------------------------------------------------- the tree ------------
def test_every_description_file_of_the_tree_is_valid(records):
    assert len(records) >= 40
    # the templates registered by scan are named here: one more is a decision (it may change a network's plan)
    assert sorted(n for n, r in records.items() if r["registered"] == "scan") == SCANNED


def test_table_families_agree_with_net_gen2(records):
    """FAMILIES and FAMILY_N of net_gen2, field by field: neither a file nor a table entry may drift."""
    described = {n for n, r in records.items() if r["kind"] == "family" and r["table"] == "net_gen2"}
    assert described == set(net_gen2.FAMILIES) - set(NOT_DESCRIBED) - set(SCANNED)   # (scanned: added by the file)
    assert set(NOT_DESCRIBED) <= set(net_gen2.FAMILIES)
    for name in sorted(described):
        assert tr.family_entry(records[name]) == net_gen2.FAMILIES[name], name
        assert records[name]["gen"]["count_define"] == net_gen2.FAMILY_N.get(name), name


def test_table_families_agree_with_net_gen3(records):
    """The chain / program member tables of net_gen3, field by field."""
    tuples = ("APPEND_GOLDEN", "S2_FAMILIES", "W3_FAMILIES", "DIRECT_FAMILIES", "PER_IMAGE", "TEMPLATE_FAMILIES",
              "TEMPLATE_LUT_BANK_FAMILIES")
    fams = {n: r for n, r in records.items() if r["kind"] == "family" and r["table"] == "net_gen2"}
    assert {n for n, r in fams.items() if r["member"]} == set(net_gen3.MEMBER_TEST) - set(NOT_DESCRIBED)
    for name, rec in sorted(fams.items()):
        if not rec["member"]:
            for t in tuples + ("DATA_NAMES", "API_PREFIX", "EXTRA_NAMES"):
                assert name not in getattr(net_gen3, t), (name, t)
            continue
        m = tr.member_entry(rec)
        assert m["MEMBER_TEST"] == net_gen3.MEMBER_TEST[name], name
        assert m["DATA_NAMES"] == net_gen3.DATA_NAMES.get(name), name
        assert m["API_PREFIX"] == net_gen3.API_PREFIX.get(name), name
        assert m["EXTRA_NAMES"] == tuple(net_gen3.EXTRA_NAMES.get(name, ())), name
        for t in tuples:
            assert m[t] == (name in getattr(net_gen3, t)), (name, t)
    for t in tuples:   # no table names a family the registry does not know
        assert set(getattr(net_gen3, t)) <= set(fams) | set(NOT_DESCRIBED), t


def test_generic_families_agree_with_the_planner(records):
    """net_plan_rules.GENERIC: the any-geometry family of a class is the record that serves it with rule generic."""
    generic = {(s["class"], n) for n, r in records.items() for s in r["serves"] if s.get("rule") == "generic"}
    assert generic == set(net_plan_rules.GENERIC.items())


@pytest.mark.parametrize("net", NETWORKS)
def test_the_planner_choice_is_a_template_that_says_it_serves_the_layer(records, net, monkeypatch):
    """Every layer of the tree's networks: the family the rules pick is described, serves the layer's class, and
    -- where the rules do not refuse the layer -- its `when` conditions hold for it."""
    monkeypatch.delenv("NET_NPZ_DIR", raising=False)
    monkeypatch.setattr(net_plan_rules, "NPZ_DIR", None)
    layers = net_json.load(str(REPO / net)).layers
    seen = 0
    for L in layers:
        fam, cls, _, _, serve = net_plan_rules.planned_family(L)
        if fam is None:
            continue
        seen += 1
        rec = records[fam]
        assert any(s["class"] == cls for s in rec["serves"]), (L["index"], fam, cls)
        if not serve:
            assert tr.serves_layer(rec, cls, net_plan_rules.facts(L)) is not None, (L["index"], fam, cls)
    assert seen


def test_network_module_families_agree_with_their_modules(records):
    """The ResNet families (registered by a network module's families(), the precedent of net_desc.py)."""
    import net_r18
    import net_r50
    for table, mod in (("net_r18", net_r18), ("net_r50", net_r50)):
        mine = {n: r for n, r in records.items() if r["table"] == table}
        own = {n: f for n, f in mod.families().items() if table == "net_r18" or n not in net_r18.families()}
        assert set(mine) == set(own), table
        for name, rec in mine.items():
            assert tr.family_entry(rec) == own[name], name
            assert rec["gen"]["count_define"] == mod.family_n().get(name), name


def test_kernel_templates_have_no_table(records):
    kernels = [r for r in records.values() if r["kind"] == "kernel"]
    assert len(kernels) >= 19
    for r in kernels:
        assert r["params"], r["name"]                            # (validate() compared them with the source)
        assert r["table"] == (None if r["name"] in SCANNED else "none"), r["name"]


def undescribed_kernels(root, recs, allow):
    """The `__global__` kernel sources below root that neither a record nor the allow list names."""
    named = set()
    for r in recs:
        named.add(r["paths"]["kernel"])
        named.update(r["paths"].get("variants", []))
    out = []
    for path in sorted(pathlib.Path(root).rglob("*.cc")):
        rel = path.relative_to(root).as_posix()
        if str(path) not in named and rel not in allow and tr.global_kernels(str(path)):
            out.append(rel)
    return out


def test_every_global_kernel_source_is_named_by_a_description(records):
    """The rule that makes registration automatic: a new kernel source below src/aiednn fails this test until a
    description file names it (or the allow list above, with a reason)."""
    root = REPO / "src" / "aiednn"
    assert undescribed_kernels(root, records.values(), KERNEL_ALLOW) == []
    for rel, reason in KERNEL_ALLOW.items():      # no stale entry, every entry with its reason
        assert reason.strip() and tr.global_kernels(str(root / rel)), rel
    named = {r["paths"]["kernel"] for r in records.values()}
    assert not [rel for rel in KERNEL_ALLOW if str(root / rel) in named]


def test_an_undescribed_kernel_source_is_found(tmp_path):
    put(tmp_path, kernel_doc(), sources=False)
    (tmp_path / "fx.cc").write_text(KERNEL_SRC)
    (tmp_path / "new_kernel.cc").write_text("template <int N>\n__global__ void fresh(int *a) {}\n")
    (tmp_path / "site_test.cc").write_text("__global__ void site(int *a) {}\n")
    (tmp_path / "host.cc").write_text("int main() { return 0; }\n")
    recs = tr.scan([tmp_path])
    assert undescribed_kernels(tmp_path, recs, {}) == ["new_kernel.cc", "site_test.cc"]
    assert undescribed_kernels(tmp_path, recs, {"site_test.cc": "a per-site example"}) == ["new_kernel.cc"]


def test_a_measured_number_is_written_in_the_file_it_quotes(records):
    perf = [(r["name"], p) for r in records.values() for p in r["perf"]]
    assert perf
    for name, p in perf:
        source = REPO / p["source"]
        assert source.is_file(), (name, p["source"])
        assert p["value"] in source.read_text(encoding="utf-8"), (name, p["value"])


def test_description_files_carry_no_site_paths():
    for root in tr.default_roots():
        for path in tr.description_files(root):
            text = pathlib.Path(path).read_text(encoding="utf-8")
            assert text.isascii(), path
            assert not re.search(r"/(scratch|home|proj|tmp)/", text), path


def test_description_files_are_not_ignored_by_git():
    """The repository ignores *.json: without the negation a shipped description file would stay untracked."""
    lines = (REPO / ".gitignore").read_text(encoding="utf-8").splitlines()
    assert "*.json" in lines and "!*" + tr.SUFFIX in lines
    assert lines.index("!*" + tr.SUFFIX) > lines.index("*.json")


# ---------------------------------------------------------------------------------------------- commands ------------
def test_list_shows_every_template(records, capsys):
    assert tr.main(["list"]) == 0
    out = capsys.readouterr().out
    lines = out.splitlines()
    assert [ln.split()[0] for ln in lines[:-1]] == sorted(records)
    assert lines[-1].startswith(f"template_registry: {len(records)} template(s): ")
    assert tr.main(["list", "--class", "pool"]) == 0
    out = capsys.readouterr().out
    assert [ln.split()[0] for ln in out.splitlines()[:-1]] == ["p8mp", "p8pl", "r18_stem"]


def test_list_json_has_no_absolute_paths(records, capsys):
    assert tr.main(["list", "--json", "--kind", "kernel"]) == 0
    docs = json.loads(capsys.readouterr().out)
    assert {d["name"] for d in docs} == {n for n, r in records.items() if r["kind"] == "kernel"}
    assert all(not d["file"].startswith("/") and "paths" not in d for d in docs)


def test_check_and_match_run(capsys):
    assert tr.main(["check"]) == 0
    assert "description file(s) valid" in capsys.readouterr().out
    assert tr.main(["match", str(REPO / NETWORKS[1])]) == 0
    out = capsys.readouterr().out.splitlines()
    assert len(out) == 120 and "0 without a template" in out[-1]
    pool = next(ln for ln in out if " pool " in ln)
    assert "p8mp (table)" in pool


# ---------------------------------------------------------------------------------------------- documentation -------
def test_the_readme_table_is_not_stale():
    """src/aiednn/README.md carries the table `template_registry.py doc` writes: a changed description file fails
    here until the table is written again."""
    readme = REPO / "src" / "aiednn" / "README.md"
    text = readme.read_text(encoding="utf-8")
    assert tr.doc_text(text, tr.doc_table(tr.scan(tr.default_roots()))) == text, \
        "stale: run python3 src/aiednn/engine/gen/template_registry.py doc"
    assert tr.main(["doc", "--check", str(readme)]) == 0


def test_doc_writes_between_the_markers_only(tmp_path, records):
    table = tr.doc_table(list(records.values()))
    assert table.startswith(tr.DOC_BEGIN) and table.endswith(tr.DOC_END)
    assert all(f"| `{name}` |" in table for name in records)
    text = "# head\n\n" + tr.DOC_BEGIN + "\nold\n" + tr.DOC_END + "\n\ntail\n"
    new = tr.doc_text(text, table)
    assert new.startswith("# head\n\n" + tr.DOC_BEGIN) and new.endswith(tr.DOC_END + "\n\ntail\n") and "old" not in new
    assert tr.doc_text(new, table) == new
    with pytest.raises(tr.RegistryError, match="no template-registry markers"):
        tr.doc_text("# no markers\n", table)
    stale = tmp_path / "README.md"
    stale.write_text(text)
    with pytest.raises(SystemExit):
        tr.main(["doc", "--check", str(stale)])
    assert tr.main(["doc", str(stale)]) == 0 and stale.read_text() == new


@pytest.mark.parametrize("doc, first", [
    ("int8 GEMM C = A . B^T on a mesh. The limits are asserts.", "int8 GEMM C = A . B^T on a mesh."),
    ("Fully connected layer (e.g. the classifier): bf16. The core keeps x.",
     "Fully connected layer (e.g. the classifier): bf16."),
    ("One sentence only.", "One sentence only."), ("No full stop", "No full stop."),
])
def test_first_sentence(doc, first):
    assert tr.first_sentence(doc) == first
