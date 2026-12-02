# Provenance

Initial contents were extracted from `mstan/ndsrecomp`'s
`recompiler/armv4t` directory.

The implementation is project-authored clean-room code for ARM/Thumb decode,
IR, interpretation, and C code emission. Platform runtimes and generated game
code are intentionally outside this repository.

The reusable ALU primitives derive from this core's existing common and GBA
instruction helpers. The portable sign-extension, instruction-operand shift and unsigned arithmetic-shift
forms also retain Matthew Stanley's 3dsrecomp helper contract at
`be2179f592ea730d44f93c53be94dd0e46c94816`. Instruction descriptor tables,
privileged state, memory systems and device behavior remain consumer-owned.

## Archived extraction candidate

Candidate: mstan/arm-recomp-core-candidate-20261124.
Root snapshot: b6057633532380f5718bc8a9fdf3f6b34c91e17a.

The candidate is fully absorbed or superseded as of bfcb8c8c29be4bed739f50876378ad08a1153dbe.
The historical extraction qualification is retained in QUALIFICATION.md.
Current implementation and licence/provenance statements supersede the
candidate snapshot; existing licence grants and third-party notices are
unchanged.
Both armv4t_gba and armv5te_nds retain standalone static-library targets in
CMakeLists.txt; the candidate requires no build restoration.
