# SPDX-License-Identifier: GPL-3.0-or-later

"""Tests for scripts/import_orca_filaments.py.

Lives in tests/python/ (not next to the script) so that nightly CI's
`pytest tests/python/` actually runs it. While it sat in scripts/ nothing
executed it and one case silently rotted for months.
"""

import json
import sys
from pathlib import Path

import pytest

# Add scripts directory to path
scripts_dir = Path(__file__).parent.parent.parent / "scripts"
sys.path.insert(0, str(scripts_dir))

import import_orca_filaments as imp  # noqa: E402

FIX = str(scripts_dir / "fixtures" / "orca")
FIX_COLLISION = str(scripts_dir / "fixtures" / "orca_collision")
FIX_VENDOR_PACK = str(scripts_dir / "fixtures" / "orca_vendor_pack")


def load_fixtures():
    return imp.load_profiles(FIX)


def test_collapse_bed_prefers_textured_skips_nil():
    r = imp.resolve_inherits(load_fixtures()["Polymaker ABS Pro @System"], load_fixtures())
    assert imp.collapse_bed(r) == 105   # textured wins
    common = {"cool_plate_temp": ["55"], "hot_plate_temp": ["nil"], "textured_plate_temp": ["nil"]}
    assert imp.collapse_bed(common) == 55  # falls through to cool


def _profile(kind, nozzle, low=None, high=None):
    resolved = {"filament_type": [kind], "filament_vendor": ["Acme"], "filament_id": "ACME1",
                "_product_name": "Test", "nozzle_temperature": [str(nozzle)]}
    if low:
        resolved["nozzle_temperature_range_low"] = [str(low)]
        resolved["nozzle_temperature_range_high"] = [str(high)]
    return resolved


@pytest.mark.parametrize("profile, base, written", [
    # Recommended range that does not contain the print temperature: widened.
    (_profile("PLA", 275, 220, 260), (190, 220), (220, 275)),
    # No range and an unmapped type: still an explicit, coherent one.
    (_profile("EVA", 230), None, (218, 242)),
    # low == high is one temperature, not a range (generic-eva shipped "200-200"):
    # the type's range applies, so nothing is written.
    (_profile("EVA", 200, 200, 200), (190, 220), None),
    # The same with no type range to fall back to: widened.
    (_profile("Unobtanium", 240, 240, 240), None, (228, 252)),
])
def test_the_nozzle_range_written(profile, base, written):
    p = imp.build_product(profile, base_type_range=base)
    assert p["nozzle"] == int(profile["nozzle_temperature"][0])
    assert (("nozzle_min" in p) and (p["nozzle_min"], p["nozzle_max"]) or None) == written


def test_build_product_from_a_library_profile():
    r = imp.resolve_inherits(load_fixtures()["Polymaker ABS Pro @System"], load_fixtures())
    p = imp.build_product(r, base_type_range=(245, 265))
    expected = {"brand": "Polymaker", "type": "ABS", "nozzle": 280, "nozzle_min": 270,
                "nozzle_max": 290, "bed": 105, "orca_id": "OGFPMABSPRO", "source": "orca"}
    assert {k: p.get(k) for k in expected} == expected


def test_build_catalog_unions_orca_and_seed():
    seed = [{"id": "creality-hyper-pla", "brand": "Creality", "name": "Hyper PLA",
             "type": "PLA", "nozzle": 215, "codes": {"cfs": "01001"}, "source": "cfs-seed"}]
    cat, _ = imp.build_catalog(FIX, seed, type_ranges={"ABS": (245, 265)}, library_marker="")
    ids = {p["id"] for p in cat}
    assert "creality-hyper-pla" in ids                 # seed preserved
    assert any(p["brand"] == "Polymaker" for p in cat)  # orca product present
    assert all("P100" not in p["id"] for p in cat)      # no placeholders


def _write_library(root, profiles):
    lib = root / "OrcaFilamentLibrary" / "filament"
    lib.mkdir(parents=True)
    for i, p in enumerate(profiles):
        (lib / f"p{i}.json").write_text(json.dumps({"type": "filament", **p}))
    return str(root)


def _orca_ids(tmp_path, profiles):
    cat, _ = imp.build_catalog(_write_library(tmp_path, profiles), [], type_ranges={})
    assert not [k for p in cat for k in p if k.startswith("_")]  # no bookkeeping keys ship
    return {p["name"]: p.get("orca_id") for p in cat}


def test_an_inherited_filament_id_is_kept_only_when_it_is_unambiguous(tmp_path):
    def base(kind, filament_id):
        return {"name": f"Acme {kind} @base", "instantiation": "false",
                "filament_id": filament_id, "filament_vendor": ["Acme"], "filament_type": [kind]}

    def child(name, kind, **own):
        return {"name": f"Acme {name} @System", "inherits": f"Acme {kind} @base",
                "instantiation": "true", **own}

    ids = _orca_ids(tmp_path, [
        # Shared by two products and owned by neither: dropped.
        base("PLA", "ACME00"), child("PLA Matte", "PLA"), child("PLA Silk", "PLA"),
        # An own id stands beside a sibling that inherits it.
        base("PETG", "ACME20"), child("PETG", "PETG", filament_id="ACME20"),
        child("PETG Matte", "PETG"), child("PETG Silk", "PETG", filament_id="ACME22"),
        # A template with a single product.
        base("ASA", "ACME10"), child("ASA", "ASA"),
    ])
    assert ids == {"PLA Matte": None, "PLA Silk": None, "PETG": "ACME20", "PETG Matte": None,
                   "PETG Silk": "ACME22", "ASA": "ACME10"}


def test_build_catalog_scopes_inherits_to_library_avoiding_vendor_base_collision():
    # Regression for the vendor-base collision bug: a same-named base profile
    # (fdm_filament_pc) exists both inside OrcaFilamentLibrary (Generic, 280)
    # and under a sibling vendor pack (Qidi, 250). Inheritance resolution for
    # library products must use ONLY the library's own base, not whichever
    # vendor copy happened to load last into the flat name->profile map.
    cat, _ = imp.build_catalog(FIX_COLLISION, [], type_ranges={})
    assert len(cat) == 1
    product = cat[0]
    assert product["brand"] == "Generic"
    assert product["nozzle"] == 280


def test_only_the_listed_vendor_pack_is_imported():
    cat, library_types = imp.build_catalog(
        FIX_VENDOR_PACK, [], type_ranges={"ASA": (240, 270), "Silk PLA": (200, 230)},
        vendor_packs=("Eryone",))
    by_key = {(p["brand"], p["name"]): p for p in cat}
    assert len(by_key) == len(cat)  # printer and nozzle variants add no rows
    # The unlisted Qidi pack and the templates are not products; the library is.
    assert sorted(by_key) == [("Eryone", "ASA"), ("Eryone", "PLA"), ("Eryone", "Silk PLA"), ("Generic", "PLA")]
    pla = by_key[("Eryone", "PLA")]
    assert (pla["type"], pla["nozzle"], pla["nozzle_min"], pla["nozzle_max"]) == ("PLA", 220, 180, 260)
    assert (pla["density"], pla["orca_id"]) == (1.24, "EFL90")
    # Eryone ASA inherits a PLA template: its own temps stand (the base profile's,
    # not the 0.2 nozzle variant's), the PLA range, density and bed do not.
    asa = by_key[("Eryone", "ASA")]
    assert (asa["type"], asa["nozzle"], asa["bed"]) == ("ASA", 265, 110)
    assert not {"density", "nozzle_min", "nozzle_max"} & set(asa)
    assert by_key[("Eryone", "Silk PLA")]["type"] == "Silk PLA"
    # A vendor pack's types stay out: Orca matches them only on that vendor's printers.
    assert library_types == ["PLA"]


def test_build_catalog_guards_against_id_collisions():
    # _merge_seed recomputes every seed id from brand+name, so a seed entry's
    # DECLARED id can never collide on its own -- the collision that _dedupe_ids
    # actually guards against is two different (brand, name) pairs that slug to the
    # same string. Here "Polymaker-ABS"/"Pro" and Orca's "Polymaker"/"ABS Pro" both
    # slug to "polymaker-abs-pro", and the differing brand means they do not merge.
    colliding_id = imp._slug("Polymaker", "ABS Pro")
    assert imp._slug("Polymaker-ABS", "Pro") == colliding_id
    seed = [{"id": "whatever-gets-recomputed", "brand": "Polymaker-ABS", "name": "Pro",
             "type": "ABS", "nozzle": 260, "source": "cfs-seed"}]
    cat, _ = imp.build_catalog(FIX, seed, type_ranges={"ABS": (245, 265)}, library_marker="")
    ids = [p["id"] for p in cat]
    assert len(ids) == len(set(ids))                    # no collision survives
    assert colliding_id in ids
    assert f"{colliding_id}-2" in ids


def test_assert_no_degenerate_ranges_rejects_any_source():
    # The catch-all gate. seed entries write nozzle_min/nozzle_max straight
    # through without going near build_product(), so this is the only check that
    # covers every product regardless of where it came from.
    ok = [{"id": "a", "nozzle_min": 190, "nozzle_max": 220}]
    imp._assert_no_degenerate_ranges(ok)  # does not raise

    for bad in ([{"id": "zero-width", "nozzle_min": 200, "nozzle_max": 200}],
                [{"id": "inverted", "nozzle_min": 250, "nozzle_max": 240}]):
        with pytest.raises(SystemExit) as exc:
            imp._assert_no_degenerate_ranges(bad)
        assert bad[0]["id"] in str(exc.value)


# Seed merge (the duplicate Generic/PETG-CF defect)

def test_merge_seed_folds_into_orca_despite_type_disagreement():
    # Orca labels their Generic PETG-CF profile with filament_type "PETG". The seed
    # entry is correctly typed "PETG-CF". Keying the merge on type made these two
    # different products, so the seed appended and _dedupe_ids renamed it
    # "generic-petg-cf-2" -- two identical Generic/PETG-CF rows in the picker.
    #
    # They must now merge into ONE product that keeps the Orca id/orca_id AND the
    # seed's cfs code, with the seed's curated type winning.
    products = [{"id": "generic-petg-cf", "brand": "Generic", "name": "PETG-CF",
                 "type": "PETG", "nozzle": 255, "orca_id": "OGFG99", "source": "orca"}]
    seed = [{"id": "generic-generic-petg-cf", "brand": "Generic", "name": "Generic PETG-CF",
             "type": "PETG-CF", "codes": {"cfs": "00014"}, "source": "cfs-seed"}]
    imp._merge_seed(products, seed)

    assert len(products) == 1
    p = products[0]
    assert p["id"] == "generic-petg-cf"
    assert p["type"] == "PETG-CF"       # seed's curated type wins over Orca's
    assert p["orca_id"] == "OGFG99"     # Orca provenance retained
    assert p["codes"]["cfs"] == "00014"  # seed's CFS code folded in, not lost


def test_merge_seed_still_appends_unmatched_entries():
    # The relaxed key must not swallow seed entries that have no Orca counterpart
    # (CFS-only variants, and the helix-seed placeholders that make a
    # filament_database.h type reachable in the picker).
    products = [{"id": "generic-pla", "brand": "Generic", "name": "PLA",
                 "type": "PLA", "source": "orca"}]
    seed = [
        {"id": "generic-ppa", "brand": "Generic", "name": "PPA",
         "type": "PPA", "source": "helix-seed"},
        {"id": "creality-cr-abs", "brand": "Creality", "name": "CR-ABS",
         "type": "ABS", "codes": {"cfs": "07001"}, "source": "cfs-seed"},
    ]
    imp._merge_seed(products, seed)

    by_id = {p["id"]: p for p in products}
    assert set(by_id) == {"generic-pla", "generic-ppa", "creality-cr-abs"}
    assert by_id["creality-cr-abs"]["codes"]["cfs"] == "07001"


def test_merge_seed_does_not_clobber_an_existing_orca_code():
    products = [{"id": "generic-pla", "brand": "Generic", "name": "PLA", "type": "PLA",
                 "codes": {"cfs": "99999"}, "source": "orca"}]
    seed = [{"id": "x", "brand": "Generic", "name": "PLA", "type": "PLA",
             "codes": {"cfs": "00001", "other": "abc"}, "source": "cfs-seed"}]
    imp._merge_seed(products, seed)
    assert len(products) == 1
    assert products[0]["codes"] == {"cfs": "99999", "other": "abc"}


def test_merge_seed_does_not_fold_plus_variant_into_base():
    # _name_key stripped "+" along with every other non-alnum character, so a seed
    # entry named "PLA+" normalized to the same key as Orca's "PLA" and merged --
    # the seed's type then won (by design, see the disagreement test above), which
    # retyped plain Generic PLA as "PLA+". "+" is a meaningful suffix (see _slug
    # and test_slug_preserves_plus_suffix): PLA+ and PLA are different products and
    # must never collide in the merge key.
    products = [{"id": "generic-pla", "brand": "Generic", "name": "PLA",
                 "type": "PLA", "source": "orca"}]
    seed = [{"id": "generic-pla-plus", "brand": "Generic", "name": "PLA+",
             "type": "PLA+", "codes": {"cfs": "10001"}, "source": "cfs-seed"}]
    imp._merge_seed(products, seed)

    by_id = {p["id"]: p for p in products}
    assert set(by_id) == {"generic-pla", "generic-pla-plus"}
    assert by_id["generic-pla"]["type"] == "PLA"            # base untouched
    assert by_id["generic-pla-plus"]["type"] == "PLA+"       # seed kept its own type
    assert by_id["generic-pla-plus"]["codes"]["cfs"] == "10001"


# Orca library type tables (the silent-PLA-fallback fix)

def test_build_catalog_returns_raw_library_types():
    # The allowlist must carry Orca's RAW filament_type, not map_type()'s
    # remapped value — Orca matches on its own vocabulary, not ours.
    #
    # Every entry in TYPE_MAP is currently an identity mapping, so asserting
    # "ABS" in library_types can't tell raw from mapped apart -- it passes
    # either way. Monkeypatch in one genuinely non-identity entry so the two
    # implementations actually diverge, and assert on that divergence: the
    # fixture's real "ABS" type must surface unchanged, while the fake mapped
    # target must NOT appear (nothing in the fixture actually has that type).
    original_type_map = dict(imp.TYPE_MAP)
    imp.TYPE_MAP["ABS"] = "NOT-ORCAS-VOCAB"
    try:
        seed = []
        products, library_types = imp.build_catalog(FIX, seed, {}, library_marker="")
        assert isinstance(library_types, list)
        assert library_types == sorted(library_types)   # deterministic output
        assert len(library_types) == len(set(library_types))  # deduped
        assert "ABS" in library_types                     # raw type survives
        assert "NOT-ORCAS-VOCAB" not in library_types      # mapped value must not leak in
    finally:
        imp.TYPE_MAP.clear()
        imp.TYPE_MAP.update(original_type_map)


def test_orca_type_overrides_target_only_real_library_types():
    # orca_match_type() (C++) returns an override's target verbatim, with no
    # check that the target is itself a real library type. That's the
    # invariant that makes orca_match_type IDEMPOTENT: if a target ever fell
    # outside the library, orca_match_type(target) could resolve to something
    # else again, and repeated application (a follow-up heal-on-boot loop)
    # would never converge. Guard it here, where the override table lives.
    #
    # This must check against the REAL shipped library, not the tiny
    # scripts/fixtures/orca/ tree used elsewhere in this file -- the fixture's
    # library_types set is deliberately minimal (a handful of test profiles)
    # and doesn't contain ASA/PLA/etc, so every real override would look
    # invalid against it. assets/filaments.json is regenerated by
    # `make regen-filaments` (network + Orca checkout required), so read the
    # committed file rather than regenerating it here.
    project_root = Path(__file__).parent.parent.parent
    with open(project_root / "assets" / "filaments.json", encoding="utf-8") as f:
        catalog = json.load(f)
    library_types = set(catalog["orca_library_types"])

    for orca_type, target in imp.ORCA_TYPE_OVERRIDES.items():
        assert target == "" or target in library_types, (
            f"override {orca_type!r} -> {target!r} targets a type outside "
            "orca_library_types; orca_match_type would not be idempotent"
        )


def test_main_carries_the_types_table_through_a_regen(tmp_path, monkeypatch):
    # `types` lives only in the output file, so a regen that dropped it would
    # delete the runtime's per-type table. Its ranges also seed products.
    types = [{"name": "ABS", "nozzle_min": 245, "nozzle_max": 265, "bed": 100}]
    out = tmp_path / "filaments.json"
    out.write_text(json.dumps({"types": types, "filaments": []}))
    seed = tmp_path / "seed.json"
    seed.write_text("[]")
    seen = {}

    def fake_build(orca, seed, type_ranges, library_marker="x", id_products=None, numbers=None):
        seen["ranges"] = type_ranges
        return [], []

    monkeypatch.setattr(imp, "build_catalog", fake_build)
    assert imp.main(["--orca", FIX, "--seed", str(seed), "--out", str(out)]) == 0
    assert seen["ranges"] == {"ABS": (245, 265)}
    assert json.loads(out.read_text())["types"] == types


def test_main_refuses_an_output_without_a_types_table(tmp_path):
    out = tmp_path / "filaments.json"
    out.write_text(json.dumps({"filaments": []}))
    seed = tmp_path / "seed.json"
    seed.write_text("[]")
    try:
        imp.main(["--orca", FIX, "--seed", str(seed), "--out", str(out)])
    except SystemExit:
        pass
    else:
        raise AssertionError("main wrote an output with no types table")
    assert json.loads(out.read_text()) == {"filaments": []}


# Ids from a second Orca tag, and the refusal to change it silently (#2026)

def _orca_tree(root, profiles):
    """A minimal resources/profiles root: one library profile per (name, id) pair."""
    lib = root / "OrcaFilamentLibrary" / "filament"
    lib.mkdir(parents=True)
    for name, filament_id in profiles:
        profile = {
            "type": "filament", "name": f"{name} @System", "instantiation": "true",
            "filament_vendor": ["Acme"], "filament_type": ["PLA"],
            "nozzle_temperature": ["210"],
        }
        if filament_id:
            profile["filament_id"] = filament_id
        (lib / f"{name}.json").write_text(json.dumps(profile))
    return str(root)


ID_TAG_ATTRIBUTION = imp.attribution("v1", "v2")
TYPES = [{"name": "PLA", "nozzle_min": 190, "nozzle_max": 230, "bed": 60}]


def _regen_inputs(tmp_path, attribution=ID_TAG_ATTRIBUTION):
    old = _orca_tree(tmp_path / "v1", [("Acme Red", "OLD1"), ("Acme Blue", "OLD2"),
                                       ("Acme Gone", "OLD3")])
    new = _orca_tree(tmp_path / "v2", [("Acme Red", "NEW1"), ("Acme Blue", None)])
    seed = tmp_path / "seed.json"
    seed.write_text(json.dumps([{
        "id": "acme-hand-added", "brand": "Acme", "name": "Hand Added", "type": "PLA",
        "nozzle": 215, "source": "vendor-spec",
    }]))
    out = tmp_path / "filaments.json"
    out.write_text(json.dumps({"_attribution": attribution, "types": TYPES, "filaments": []}))
    return old, new, str(seed), out


@pytest.mark.parametrize("tags, extra, written", [
    (("v1", "v2"), [], None),  # would drop the catalog's ids tag
    (("v1", "v2"), ["--orca-ids", "NEW", "--orca-id-tag", "v3"], None),  # would move it
    (("v1", "v2"), ["--orca-ids", "NEW", "--orca-id-tag", "v3", "--allow-id-tag-change"], "NEW1"),
    (("v1",), [], "OLD1"),  # a catalog that never had one
    (("v1",), ["--orca-ids", "NEW"], None),  # an ids root without its tag
])
def test_main_guards_the_ids_tag(tmp_path, tags, extra, written):
    old, new, seed, out = _regen_inputs(tmp_path, attribution=imp.attribution(*tags))
    before = out.read_text()
    args = ["--orca", old, "--seed", seed, "--orca-tag", "v1", "--out", str(out),
            *[new if a == "NEW" else a for a in extra]]
    if written is None:
        with pytest.raises(SystemExit):
            imp.main(args)
        assert out.read_text() == before
    else:
        assert imp.main(args) == 0
        by_name = {p["name"]: p for p in json.loads(out.read_text())["filaments"]}
        assert by_name["Red"]["orca_id"] == written


def test_main_takes_ids_from_the_ids_tag_and_keeps_seed_rows(tmp_path):
    old, new, seed, out = _regen_inputs(tmp_path)
    assert imp.main(["--orca", old, "--orca-ids", new, "--orca-id-tag", "v2",
                     "--seed", seed, "--orca-tag", "v1", "--out", str(out)]) == 0
    doc = json.loads(out.read_text())
    by_name = {p["name"]: p for p in doc["filaments"]}
    assert by_name["Red"]["orca_id"] == "NEW1"
    # No id at the ids tag, or absent from it: the old-scheme id must not survive.
    assert "orca_id" not in by_name["Blue"]
    assert "orca_id" not in by_name["Gone"]
    assert by_name["Hand Added"]["source"] == "vendor-spec"
    assert doc["_attribution"] == ID_TAG_ATTRIBUTION


def test_build_product_carries_max_flow_only_where_it_differs_from_its_type():
    r = {"filament_type": ["PLA"], "filament_vendor": ["Acme"], "_product_name": ["PLA"],
         "nozzle_temperature": ["210"], "filament_max_volumetric_speed": ["21"]}
    assert imp.build_product(r, (190, 220), base_numbers={"max_volumetric_speed": 12.0})["max_volumetric_speed"] == 21.0
    assert "max_volumetric_speed" not in imp.build_product(r, (190, 220), base_numbers={"max_volumetric_speed": 21.0})
    # A type with no flow of its own: the product's stands.
    assert imp.build_product(r, (190, 220))["max_volumetric_speed"] == 21.0


def test_type_numbers_take_the_generic_profile_then_a_base_template(tmp_path):
    root = _write_library(tmp_path, [
        {"name": "fdm_filament_common", "instantiation": "false",
         "filament_type": ["PLA"], "filament_max_volumetric_speed": ["12"]},
        {"name": "fdm_filament_pps", "instantiation": "false", "inherits": "fdm_filament_common",
         "filament_type": ["PPS"], "filament_max_volumetric_speed": ["4"]},
        {"name": "fdm_filament_tpu", "instantiation": "false", "inherits": "fdm_filament_common",
         "filament_type": ["TPU"], "filament_max_volumetric_speed": ["3.2"]},
        # The Generic product outranks the template of its own type.
        {"name": "Generic TPU @System", "instantiation": "true", "inherits": "fdm_filament_tpu",
         "filament_max_volumetric_speed": ["3.6"]},
        # Orca spells our "Silk PLA" as "PLA Silk".
        {"name": "Generic PLA Silk @System", "instantiation": "true",
         "inherits": "fdm_filament_common", "filament_type": ["PLA"],
         "filament_max_volumetric_speed": ["7.5"], "filament_flow_ratio": ["0.95"]},
    ])
    numbers = imp.type_numbers(imp._library_profiles(root), ["TPU", "PPS", "Silk PLA", "PEEK"])
    assert numbers == {"TPU": {"max_volumetric_speed": 3.6}, "PPS": {"max_volumetric_speed": 4.0},
                       "Silk PLA": {"max_volumetric_speed": 7.5, "flow_ratio": 0.95}}


def test_apply_type_numbers_writes_each_row_and_drops_a_stale_one():
    types = [{"name": "PLA"}, {"name": "PEEK", "max_volumetric_speed": 9.0}]
    imp.apply_type_numbers(types, {"PLA": {"max_volumetric_speed": 12.0}})
    assert types == [{"name": "PLA", "max_volumetric_speed": 12.0}, {"name": "PEEK"}]
