"""Standalone offline measurement engine for Fmvst Piano.

This package is deliberately separate from the real-time synthesis core.
It analyzes user-owned WAV/AIFF recordings and writes portable .fmpreset
parameter banks; it never copies PCM sample data into a preset.
"""
__all__ = ["cli", "preset"]
