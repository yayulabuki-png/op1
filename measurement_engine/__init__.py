"""Standalone offline measurement engine for Fmvst Piano.

This package is deliberately separate from the real-time synthesis core.
It analyzes user-owned WAV/AIFF recordings and writes portable .fmpreset
parameter banks; it never copies PCM sample data into a preset.
"""

# One shared range for factory-data generation, offline preset writing, and
# the runtime preset loader. B=0.25 at partial 128 reaches about 64.006x.
MIN_PARTIAL_FREQUENCY_RATIO = 0.25
MAX_PARTIAL_FREQUENCY_RATIO = 65.0

# Only linear PCM and IEEE float are accepted for precision phase/decay analysis.
# Companded/adaptive codecs can alter waveform phase and transient/tail shape.
LOSSLESS_AUDIO_SUBTYPES = frozenset({
    "PCM_S8", "PCM_16", "PCM_24", "PCM_32", "PCM_U8", "FLOAT", "DOUBLE",
})

__all__ = [
    "cli", "preset",
    "MIN_PARTIAL_FREQUENCY_RATIO", "MAX_PARTIAL_FREQUENCY_RATIO", "LOSSLESS_AUDIO_SUBTYPES",
]
