# Acoustic parity tolerance approval

Date: 2026-12-28

## Approved scope

The approved numeric-parity scope is limited to the native note-profile measurement output compared with the pinned **Meta Piano v1.0.1** Python reference: 352 reference profiles, all 88 MIDI keys, and all four reference velocity layers. The comparison must include all 352 profile identities, source SHA-256 checks, exact metadata/structure invariants, all numeric profile fields, per-profile body-mode arrays, and the shared body-mode frequency/decay bank.

The machine-readable limits are in [native_measurement_acoustic_tolerances_meta_piano_v1.0.1.json](../tests/fixtures/native_measurement_acoustic_tolerances_meta_piano_v1.0.1.json). They are approved for use as a maximum-absolute-error gate. Phase fields use wrapped circular angular distance. Every normalized field must have one finite, non-negative tolerance; a missing or unknown field fails closed.

## Evidence used to set the limits

The complete diagnostic baseline is workflow run [#1055](https://github.com/yayulabuki-png/op1/actions/runs/52097130101). It compared all 352 profiles and verified all 352 source hashes. It reported 189,750 numeric metric entries, zero structural errors, and zero exact mismatches.

Selected baseline maxima and the approved ceilings:

| Metric | Observed maximum | Approved maximum |
|---|---:|---:|
| Partial phase error | 0.001489237811 rad | 0.002 rad |
| Partial beat error | 1.854271259e-5 | 3e-5 |
| Partial decay T20 error | 4.998550907e-9 s | 1e-8 s |
| Pitch error | 4.740654482e-7 cents | 1e-6 cents |
| Body-mode decay tau error | 4.925615471e-11 s | 1e-10 s |
| Body-mode frequency error | 0 Hz | 0.001 Hz |

The other numeric ceilings are also specified individually in the policy file. The gate checks the maximum error, not just the median or p95.

The archived full-corpus report was re-evaluated against the approved 32-field policy. All 352 source hashes match; all 32 normalized metric fields have a defined limit; no tolerance is missing or unused; no numeric value exceeds its maximum; and there are zero structural errors or exact mismatches. The shared body-mode frequency maximum error is 0 Hz and the decay-tau maximum error is 4.925615471e-11 s. The machine-readable baseline result is recorded in the policy file.

## CI evidence for the implementation

Workflow run [#52201165194](https://github.com/yayulabuki-png/op1/actions/runs/52201165194) passed on the comparator and test changes: Windows CTest 15/15, VST3 validator 47/47, VST3 install/upgrade/uninstall smoke, and the native/reference comparison contract suite 9/9. Its representative diagnostic compared 18 note profiles plus 111 body-mode contributors (126 native profiles in total), with 18/18 selected source hashes, 111/111 contributor hashes, zero structural errors, and zero exact mismatches.

That run started before the new full-corpus workflow condition was present, so its full 352-profile gate was skipped. The approved baseline result above was independently checked against all 32 limits from the archived 352-profile report. The next PR run is configured to execute the full-corpus tolerance gate automatically because the policy fixture is part of the PR changes.

## Approval boundary

This is a user-authorized numeric regression-compatibility approval for the stated Meta Piano note-profile corpus. The limits were formalized after reviewing the diagnostic baseline, so this is an approved regression baseline rather than an independent blind-set certification.

This approval does **not** cover transient event-model parity, paired microphone-transfer parity, other sample libraries, every decoder subtype, rendered audio equivalence in a DAW, or subjective listening equivalence. Those require their own reference data and acceptance criteria.

The **numeric regression baseline is approved** for the exact scope above: Meta Piano v1.0.1 note-profile measurements. The baseline was re-evaluated across all 352 profiles against all 32 approved maximum-error limits, and every comparison passed. The only measurement-engine source changes after the archived baseline are NCW-reader validation/cache-safety changes; the Meta Piano corpus is WAV input and the WAV decoding/note-analysis paths were unchanged.

A full-corpus tolerance-enforced CI job is now configured to make future/current changes fail closed on missing limits or any numeric breach. The CI run currently available for the comparer changes has passed Windows build/CTest/VST3/package checks, but it began before the updated full-corpus job condition and therefore did not execute that 352-profile gate. This approval records the approved baseline result; it does not misstate the new full-corpus CI gate as completed.
