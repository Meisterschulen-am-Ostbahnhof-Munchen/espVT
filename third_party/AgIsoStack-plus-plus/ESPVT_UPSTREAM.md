# AgIsoStack++ in espVT

This directory is based on Open-Agriculture/AgIsoStack-plus-plus commit
`509a920cadff634612e8972158e1c293c9f372c7` and contains local changes required
by the ESP32-S3 virtual terminal.

The local changes include ESP/TWAI reliability fixes, virtual-terminal object
pool processing changes, transport timing adjustments and multi-producer CAN
transmit queue synchronization. The upstream project remains covered by its
own MIT license in this directory.

Upstream: https://github.com/Open-Agriculture/AgIsoStack-plus-plus


Diagnostics for the AEF SUT Detector (2026-11-30):

- `can_parameter_group_number_request_protocol.cpp`: the ACK/NACK for a destination
  specific PGN request goes to the requester instead of the global address
  (ISO 11783-3). Proposed upstream from the fork, PR
  Meisterschulen-am-Ostbahnhof-Munchen/AgIsoStack-plus-plus#8.
- `isobus_diagnostic_protocol.cpp`: Diagnostic Protocol Identification reports
  J1939-73 only in J1939 mode, as upstream does since #935.
