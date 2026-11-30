# AgIsoStack++ in espVT

This directory is based on Open-Agriculture/AgIsoStack-plus-plus commit
`509a920cadff634612e8972158e1c293c9f372c7` and contains local changes required
by the ESP32-S3 virtual terminal.

The local changes include ESP/TWAI reliability fixes, virtual-terminal object
pool processing changes, transport timing adjustments and multi-producer CAN
transmit queue synchronization. The upstream project remains covered by its
own MIT license in this directory.

Upstream: https://github.com/Open-Agriculture/AgIsoStack-plus-plus


## Object pool parse result hook

`VirtualTerminalServer::object_pool_parse_finished(workingSet, success)` is
called from `update()` after a transferred or restored pool was answered,
outside the working set list lock. espVT uses it to tell the operator that a
pool was rejected. The name and signature follow upstream (#800/#801), so the
override keeps working after the switch to the upstream submodule.

## AEF conformance fixes (ISO11783-06-001, 2026-11-30)

- A pool without a Working Set object is rejected with an End of Object Pool
  error (any other error) instead of dereferencing the missing object, as
  upstream does.
- Working Set Maintenance without the initiating bit from a client without a
  connection is NACKed (AEFE 099); the former local "resume" that restored the
  stored pool is removed.
- `send_acknowledgement()` addresses the NACK to the client instead of global.
- Store Version checks the label (ISO 11783-6 E.1.1, plus * ? < > | / : that
  the AEF test rejects), lets a blank label overwrite the last stored version
  (E.4) and replaces an existing copy with the same label instead of
  appending to it.
