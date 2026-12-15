"""Top-level report helpers and CLI convenience entry (`dlc.report`).

Exposes the Stage 9 JSON/HTML report builder alongside the visual 3-page PDF
report generator (:mod:`dlc.pdf_report`).
"""

from __future__ import annotations

from .pdf_report import default_pdf_path, extract_report_model, generate_pdf_report
from .stages.report import build as build_stage_report

__all__ = [
    "build_stage_report",
    "default_pdf_path",
    "extract_report_model",
    "generate_pdf_report",
]
