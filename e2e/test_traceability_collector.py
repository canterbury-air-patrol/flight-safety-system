"""Unit tests for the traceability collector in conftest.py (todo/109).

No server, database or docker: these exercise the pure functions that turn
pytest's terminal stats into the artifact the CAP merged report reads.
"""
from __future__ import annotations

from types import SimpleNamespace

import pytest

from conftest import _build_traceability_report


def _item(nodeid: str, *test_ids: str) -> SimpleNamespace:
    """A collected item carrying one satisfies marker."""
    marker = SimpleNamespace(args=test_ids)

    def iter_markers(name: str):
        return [marker] if name == "satisfies" else []

    return SimpleNamespace(nodeid=nodeid, iter_markers=iter_markers)


def _report(nodeid: str) -> SimpleNamespace:
    return SimpleNamespace(nodeid=nodeid)


@pytest.mark.parametrize(
    ("category", "outcome"),
    [
        ("passed", "passed"),
        ("failed", "failed"),
        ("error", "failed"),
        ("skipped", "skipped"),
        ("xfailed", "xfailed"),
        ("xpassed", "xpassed"),
    ],
)
def test_every_pytest_category_is_recorded_as_itself(category: str, outcome: str) -> None:
    """An expected failure is negative evidence, never not-run."""
    report = _build_traceability_report(
        [_item("e2e/test_x.py::test_a", "TC-SRV-001")], {category: [_report("e2e/test_x.py::test_a")]}
    )
    assert report == {"TC-SRV-001": [{"nodeid": "e2e/test_x.py::test_a", "outcome": outcome}]}


def test_a_tagged_test_with_no_result_is_not_run() -> None:
    """Deselected or aborted before it ran: nothing was shown either way."""
    report = _build_traceability_report([_item("e2e/test_x.py::test_a", "TC-SRV-001")], {})
    assert report["TC-SRV-001"][0]["outcome"] == "not-run"


def test_one_test_claiming_two_ids_appears_under_both() -> None:
    """Each ID carries its own entry."""
    report = _build_traceability_report(
        [_item("e2e/test_x.py::test_a", "TC-SRV-001", "TC-MAV-002")], {"passed": [_report("e2e/test_x.py::test_a")]}
    )
    entry = [{"nodeid": "e2e/test_x.py::test_a", "outcome": "passed"}]
    assert report == {"TC-MAV-002": entry, "TC-SRV-001": entry}


@pytest.mark.parametrize("earlier", ["passed", "skipped", "xfailed", "xpassed"])
@pytest.mark.parametrize("failure", ["failed", "error"])
def test_a_failure_in_any_phase_outranks_every_other_outcome(earlier: str, failure: str) -> None:
    """One nodeid, two phase reports: a skip in the body then an error in teardown is a failure."""
    nodeid = "e2e/test_x.py::test_a"
    report = _build_traceability_report(
        [_item(nodeid, "TC-SRV-001")], {earlier: [_report(nodeid)], failure: [_report(nodeid)]}
    )
    assert report["TC-SRV-001"] == [{"nodeid": nodeid, "outcome": "failed"}]
