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
- Delete Version and Load Version with a label of spaces only refer to the
  version last stored by the client (E.8); the server keeps that label per
  client NAME.
- `can_network_manager.cpp`: a control function restored from the inactive
  list is credited for the running address claim roll-call, as upstream does.
  Without it a client that re-claimed its address after another NAME had used
  it was pruned 755 ms later.
- PGN request protocol: `get_is_processing_global_request()` tells a callback
  whether the request went to global. The diagnostic protocol answers a global
  request to global (multi-packet as BAM) and only a destination specific
  request to the requester (ISO 11783-3). A destination specific Request for
  Address Claimed is no longer NACKed; the network manager answers it.
  Control Function Functionalities (FC8E) follow the same rule.
- Software Identification starts with the number of fields and is padded to
  8 bytes; Control Function Functionalities omit trailing zero option bytes,
  so a functionality without options reports 0 option bytes (both as
  upstream, ISO 11783-12).
- Working set members: the VT server processes Working Set Master/Member
  (FE0D/FE0C, ISO 11783-7 10.2). Commands of a member act on the pool of its
  master (ISO 11783-6 4.6.2); responses go to the master unless the VT and the
  working set are both version 4 or later. Upstream has its own, larger
  implementation (get_response_destination()).
- Connection start (ISO 11783-6 4.6.6.2 step 5 as amended by AEFE 084, AEFE
  099): a working set connection starts only if the client sent a Working Set
  Master message since its previous maintenance, and for version 3 or later
  with the initiating bit. Byte 2 = FF is "not available" (don't care), never a
  set initiating bit; for version 2 or prior byte 2 is reserved (G.3). The
  initiating bit during a connection (version 3 or later) is a shutdown.
- A working set becomes active by itself after its pool was accepted only if
  its Working Set object is selectable (AEF ISO11783-06-005 test 4).
- TP: a Clear To Send that asks again for packets already sent makes the
  originator resend them, also while it waits for the End of Message
  Acknowledgement; a CTS for a packet after the next unsent one is a bad
  sequence number (AEF ISO11783-03-001; fork branch
  `fix/tp-cts-retransmission`).
- VT status reports FF as the active working set master address when no
  working set is active (ISO 11783-6 G.2 allows FE, FF or the VT's own
  address; the AEF test ISO11783-06-005 expects FF).
- General commands for AEF ISO11783-06-011, backported from upstream where it
  has them: Select Input Object checks the object type (InputBoolean too),
  disabled state, visibility on the active mask and the option byte, and
  tracks the object open for input; ESC (0x92) closes it through the virtual
  `abort_input()`; Change End Point (0xA9) and Change Polygon Scale (0xB7)
  are answered; Change Child Position accepts Auxiliary Function Type 2 as
  parent. Get Attribute Value (0xB9) is answered from `get_attribute()`
  (not in upstream yet).
- Macros: backport of the upstream guard in `execute_macro()` (a macro that is
  already running is not run again, at most 16 nested; the AEF Event_1.iop
  pool nests 9 from one key press). On ESP-IDF a nested
  macro is also refused when less than 6 KB of the thread's stack is left.
  `isobus_virtual_terminal_server.cpp` is built with `-Os` (main/CMakeLists.txt):
  at -O2 `process_connection_dependent_messages()` had a 7 KB frame, so a
  circular On Show / Change Active Mask chain overflowed the 24 KB CAN thread
  after 2-3 levels (AEF ISO11783-06-013); at -Os it is 480 bytes and a level
  takes about 1 KB.
- Macro events: Enable/Disable Object runs On Enable / On Disable, Change
  Font/Line/Fill Attributes run their events, and `abort_input()` runs On ESC
  (upstream runs none of them). `send_esc_message()` sends the VT ESC message.
  AEF ISO11783-06-013: a macro disables the inputs and only their On Disable
  macro enables them again, so the inputs could no longer be opened.
- `execute_macro_as_rx_message()` accepts macro commands longer than 8 bytes
  (Change Child Position has 9, Change String Value any length); upstream drops
  them, which broke the mask event chain of AEF ISO11783-06-013.
- Commands that a macro executes get no response: every VT to ECU message of
  the server goes through `send_unless_macro_response()`, which drops the
  command responses (0x92, 0xA0-0xBF) while a macro runs on the thread. Event
  messages are still sent. AEF ISO11783-06-013 checks this.
- TWAI plugin: `write_frame()` doesn't wait for room in the driver's TX queue
  (timeout 0 instead of 100 ms) and logs failures rate-limited. Without a
  partner on the bus the queue stays full, and the 100 ms wait per frame in
  the CAN update thread (under `hardwareChannelsMutex`) made the VT stop
  reacting. espVT's can_monitor drops the stale queued frames while the
  controller is error passive. Those frames never reached a receiver;
  the stack counts them as sent, so a TP/ETP session with dropped frames ends
  through its timeout (no partner could answer it anyway) and an address
  claim is sent again on the next Request for Address Claim. A failure is
  logged on the first attempt, every 100th and when the error code changes.
- Address claim: after claiming an address of 128 to 247 an ICF stays silent
  for 250 ms (ISO 11783-5, AEF MinCF-1419). `send_can_message()` holds such
  messages back (up to 64, payload copied) and sends them after the silence.
- DM1 and the VT status message run on a fixed 1 s grid instead of "1 s after
  the last one", which drifted by the update latency (AEF MinCF-1432).
- TP: the abort carries the sender's role in byte 3 (0xFC originator, 0xFD
  responder) instead of 0xFF. A CTS with 0 packets puts the connection on hold
  (its next packet number is no longer checked); on hold the originator aborts
  with a timeout after T4 = 1050 ms without a new CTS (AEF MinCF-1911, 2943,
  3269, 3271, 3272).
- The address violation DTC (SPN 2000+SA, FMI 31) becomes inactive 10.5 s
  after the last violation, and a DM1 without DTCs is sent once when the last
  active DTC becomes inactive (AEF MinCF-1383/1432 wait for it).
- `DiagnosticProtocol::set_previously_active_dtc_messages_supported(false)`
  stops answering DM2/DM3 requests, so they get a NACK; espVT uses it.
- The post-claim silence is 260 ms from queuing the claim, so that it is at
  least 250 ms from the claim on the bus.
- Delete Object Pool clears the managed working set's pool (raw data, object
  tree, processing state); before, the next transfer was ignored as a
  retransmission of the still active pool (AEF UT graphical tests).
- Font Attributes with proportional rendering (style bit 7) take the size byte
  as the font height in pixels: `get_font_height_pixels()` returns it and
  `get_font_width_pixels()` two thirds of it. Change Font Attributes and
  Change Attribute (font size) accept any size for proportional fonts (AEF IVA
  proportional text calibration used size 24, which drew 1 px high).
- Key Group parsing taken from upstream main: the number of macros is the
  byte after the number of objects, before the object list. The old parser
  read the object list one byte early and rejected valid Key Groups in End of
  Object Pool (AEF UT CAN tests, faulty object = the Key Group).

## Review follow-ups (espVT PR #24, 2026-12-04)

- Post-claim silence: a Request for Address Claim during the 250 ms no
  longer ends it (state SendReclaimAddressOnRequest counts as claimed).
- Deferred messages: when the source lost its address, or sending still
  fails 1 s after the silence (e.g. a busy TP session), the completion
  callback gets a failure instead of nothing; a failed send is retried on the
  next update meanwhile.
- Control Function Functionalities keep one pending destination per
  destination specific requester (and a flag for a global request), so a
  second request before the answer does not drop the first requester.
- TP: a CTS that asks for more packets than are left is cut to the last
  packet; the originator never sends a packet past the end of the message.
- DM1 and the VT status message: the fixed grid restarts at now when an
  update is more than a tenth of a period late, so two messages are at least
  0.9 periods apart. A DM22 clear of the last active DTC sends the empty DM1
  like set_diagnostic_trouble_code_active(..., false) (ISO 11783 mode).
- Working Set Maintenance: a maintenance message after the initiating-bit
  shutdown keeps the shutdown marker (timestamp 1) instead of reviving the
  connection.
- Working set members (VT and working set version 4 or later): every
  response of process_connection_dependent_messages() goes to the source of
  the command, so a member gets its own responses. Before version 4 the source
  is already rewritten to the master.
- Delete Object Pool: VirtualTerminalServerManagedWorkingSet::delete_object_pool()
  leaves an already empty object tree alone; espVT clears the tree itself in
  its delete_object_pool() hook while its renderer is locked out, and makes
  the working set inactive (VT status FF).
- Change Attribute of a Font Attributes style that clears the proportional
  bit is rejected (Invalid value) while the size byte is no fixed font size.
