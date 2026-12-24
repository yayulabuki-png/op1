"""Standalone offline measurement engine for Fmvst Piano.

This package is deliberately separate from the real-time synthesis core.
It analyzes user-owned WAV/AIFF recordings and writes portable .fmpreset
parameter banks; it never copies PCM sample data into a preset.
"""

# One shared range for factory-data generation, offline preset writing, and
# the runtime preset loader. B=0.25 at partial 128 reaches about 64.006x.
MIN_PARTIAL_FREQUENCY_RATIO = 0.25
MAX_PARTIAL_FREQUENCY_RATIO = 65.0

__all__ = [
    "cli", "preset",
    "MIN_PARTIAL_FREQUENCY_RATIO", "MAX_PARTIAL_FREQUENCY_RATIO",
]
