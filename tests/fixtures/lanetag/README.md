# lanetag-klipper contract vectors

Copies of `vectors/lanetag/<major>.x/` from prestonbrown/lane-status-spec, the shared test
vectors for lanetag-klipper's screen contract (REFERENCE.md Part D §1.6). lanetag-klipper
replays them against its producer; `tests/unit/test_spool_tag_providers.cpp` reads the same
files for HelixScreen's parser and call builders, and the mock replays them as the producer.

Source: lane-status-spec `3cbc7f33f5` (PR #16, contract 1.1 draft). Contracts 1.0 and 1.1 are not frozen:
refresh these files from the spec repo, never edit them here. A disagreement is a spec issue.
