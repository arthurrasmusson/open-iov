"""risc-v-gsp-rm-debugger automation harness.

Two stdlib-only orchestration tools:

* :mod:`harness.portability_matrix` - multi-version/multi-target probe + demo
  orchestration with a cross-target delta report (roadmap R6, H4.1);
* :mod:`harness.mutation_harness` - bounded, seeded mutation of the demo
  firmware's mailbox input surface (roadmap R5, H4.3).

Both are development tools; see docs/18-HARNESS-AUTOMATION.md.
"""
