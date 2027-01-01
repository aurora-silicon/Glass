# Native connect (Windows-run handshake): ways it can fail

Written before the code, 2026-11-17. Design authority: Centauri native ACI
driver contract. Each entry names the failure and
what the end-to-end run must show. "Record" means a fixed-size registry
diagnostic record that holds counts, lengths, indices, cipher identifiers and
status codes only: never frame contents, never key bytes.

States used below: Idle, Associating, Unauthorized (associated, only EAPOL
passes), Authorized (keys installed and port opened), Disconnecting.

## A. Building the connect request

- A1. Key material in a keyless request: any nonzero byte at 0x4a..0x6b, or TLV
  313 present. Show: byte-exact request compared against the keyed layout with
  only those fields changed.
- A2. Any other byte of the measured layout drifts (offsets, TLV order,
  lengths, command 0x20000). Show: same byte-exact comparison.
- A3. Bad input reaches the firmware: empty or over-long SSID, BSS not in the
  scan or known tables, band above 1, network not WPA2-CCMP. Show: refused
  before any command is written.
- A4. Request sent in the wrong state: scan active, session in use, device not
  ready, radio off. Show: refused, no command written.
- A5. TLV area overflows the 1024-byte payload. Show: refused.

## B. Judging the result

- B1. Association event status 0 arrives and connect-complete never does.
  Must be success with no fault and no recovery request.
- B2. Association event with nonzero status. On its own it neither succeeds
  nor faults (the firmware may report an interim status before the final
  one); the outcome is decided by a later status-0 association event, a
  connect-complete, a disconnect event or the deadline. Every status seen is
  recorded.
- B3. Connect-complete with nonzero status, before or after the association
  event. Failure; if Windows was already told "associated", a disassociation
  indication follows and the port is closed.
- B4. Connect-complete status 0 after association. Must not open the port.
- B5. Neither event before the deadline. The driver sends a disconnect to
  cancel; the session is reusable if that is acknowledged and faults only if
  it is not. A reachable-but-silent network must not burn the three-per-hour
  bus restarts while Windows retries once a minute.
- B6. Disconnect event (0x80000003 / 0x80000004) while Associating or
  Unauthorized. Clean failure or disassociation; port closed; queues cleared.
- B7. Windows aborts mid-connect (abort task, disconnect task, dot11 reset).
  Ends cancelled, firmware disconnected, next connect works.
- B8. Nonzero reply status to the connect command. Failure, no fault.
- B9. A stale association event from an earlier attempt counted as this
  attempt's success. Show: event counter is snapshotted before the command.
- B10. A second connect task while Unauthorized (Windows retried within
  seconds on boot 33). First association is torn down first; no double use
  of the session.

## C. What Windows is told

- C1. Port reported as already authorized. Windows then never starts its
  handshake. Show: the association indication carries PortAuthorized = 0.
- C2. Association request frame absent, or its RSN element differs from the
  TLV 48 body sent to the firmware. Show: byte comparison of the two.
- C3. Indications out of order. Association result must come before connect
  complete; nothing after a failed result claims a link.
- C4. Success reported while the gate is still closed to EAPOL. Windows would
  wait for message 1 forever. Show: gate is in Unauthorized before the
  association indication is sent.
- C5. Windows' handshake times out and it sends a disconnect task. Clean
  teardown, no fault, no recovery.

## D. The port gate on the data path

- D1. A non-EAPOL frame passes up or down while Unauthorized.
- D2. An EAPOL frame is dropped while Unauthorized (the old 2 s settle window
  on receive; the old "not connected" refusal on transmit).
- D3. Message 1 arrives in the same poll as the association event and is
  lost. Control events are drained before data in a pass, so the gate must
  already be Unauthorized when that pass reaches the data ring.
- D4. Frame shorter than 14 bytes: ethertype read out of bounds.
- D5. VLAN-tagged or LLC/SNAP EAPOL (ethertype not at offset 12). Treated as
  not EAPOL, dropped and counted.
- D6. Gate left open after disconnect, deauthentication, recovery, radio off
  or device stop, so the next association starts Authorized.
- D7. Windows submits message 2 before the transmit ring is open. The frame
  waits; it is not dropped and goes out when the ring opens.
- D8. An EAPOL transmit fails at the ring and nobody notices. Counted
  separately from data transmit failures, with the completion status.
- D9. Received frames carrying footer bit 24 (extended prefix) are lost.
  They are now delivered from the 16-bit offset at +2 as Linux
  data_rx_frame does (WifiRxExtendedPrefix, default 1); one whose offset
  falls outside the buffer, or every one with the value 0, is dropped and
  counted, split EAPOL / other, so a silent loss is visible.
- D10. Frames queued before this association leak into it. Both queues are
  cleared when a connect starts and when the gate closes.
- D11. Frames delivered to a cancelled or stopped NetAdapter queue.

## E. Key messages from Windows

- E1. Key bytes reach a record, a debug print, the command history, or
  survive in stack or pool after the handler returns. Show: a known key
  pattern fed through the harness appears nowhere in any output or record,
  and local copies are zeroed.
- E2. Malformed message accepted: length overflow, zero keys, unknown cipher,
  CCMP key not 16 bytes, group key index above 3, pairwise key without a peer
  address, peer address not the associated BSSID.
- E3. Key message accepted while not associated, or for another port.
- E4. Success reported, or the port opened, without a key having reached the
  firmware (AciSetMasterKey 0x30000 refused or never answered), or with
  AciHostAuthorization 0x10 refused. Show: each fails the add and leaves the
  port EapolOnly with slot 40 unchanged and no data frame on TR25; a later
  add that lands opens it. Also: the port opened by a group key alone, or by
  a pairwise key installed for an earlier association. Show: a group key
  first installs but leaves the port EapolOnly with no 0x10 and no TR25 open;
  only this association's pairwise key opens it.
- E5. A cipher we do not handle (TKIP, WEP, GCMP, BIP) accepted silently.
- E6. Re-key: a second add for a live index must replace the first.
- E7. Delete-keys and default-key-id messages fault or are refused in a way
  that makes Windows drop a healthy link.
- E8. The crash-capture suppression flag is not set before the first key byte
  goes to the firmware.
- E9. A firmware command id outside the confirmed set plus the three
  Addendum A ids (AciSetMasterKey 0x30000, AciHostAuthorization 0x10,
  AciGetPrivacyConfig 0x31 / 0x70031), or any firmware command written for a
  rejected key message. Show: every id the radio source writes, every command
  in the key runs, and no command at all for each rejected message.
- E10. The start-time AciGetPrivacyConfig probe (0x31, then 0x70031) misleads
  or hurts: a refused or unanswered probe fails the start, faults the session
  or requests recovery; PortV1 slots 37-38 do not say which opcode answered
  (0 = neither) and with what status; an association wipes them. The probe's
  no-fault timeout must not spread: any other command that is never answered
  still faults the session.

## F. Removing the passphrase interfaces

- F1. Any IOCTL that accepts a passphrase or PMK in the default mode (section K
  has the other mode).
- F2. An old caller of a removed IOCTL crashes the driver instead of getting
  a clean "invalid request".
- F3. Status and scan IOCTLs stop working for diagnostics.

## G. Teardown and recovery

- G1. Device stop or D0 exit while Unauthorized: touching a deleted adapter
  (the boot 44 class), queues not cleared, firmware left associated.
- G2. Fault while Unauthorized: recovery requested once, state fully reset,
  Windows told it is disassociated.
- G3. Recovery loop: repeated connect failures each consuming a bus restart.
- G4. Shutdown while associated (known hypervisor fault when the radio is
  connected at shutdown). Hardware procedure: disconnect first.

## H. Capabilities advertised to Windows

- H1. New key-table and exemption-list sizes make the adapter fail to start.
  Hardware: start and scan are checked before any connect is attempted.
- H2. Advertising something not built (management frame protection, fast
  transition, SAE) so Windows picks a path the driver cannot finish.
  RSNA (802.1X)/CCMP is advertised with WifiEnterprise (default 1): it uses
  the same keyless join and Windows-run handshake as RSNA-PSK. Open
  networks are a separate join case that installs no key. It has not been
  tried on hardware.

## I. Receipts

- I1. A record of variable size or with free-form content. Records are fixed
  DWORD arrays with a documented meaning per slot.
- I2. A counter with two meanings. Each counter is incremented in one place.
- I3. Record written while holding the bus lock.

## J. Throughput

- J1. The firmware's own roam/background scans take the radio off channel
  for seconds while connected (Linux measured 72% ping loss). Command
  0x20016 is sent at every port open (WifiRoamScanOff, default 1).
- J2. Windows is told a fixed guess for the link speed. The firmware's link
  status (20) and station counters (0xb0001) are queried every
  WifiLinkStatsMs and the measured rates go to NetAdapterCx and WiFiCx.
- J3. A Windows scan while data moves leaves the channel for ~2 s and stalls
  TCP. Manual/background scans within WifiBusyScanDeferMs of traffic are
  answered from the cache; an idle link scans normally.
- J4. One malformed RX completion stops CR207 for good. It is skipped and a
  known buffer reposted, as Linux does (WifiRxBadSkip, default 1).

## K. Firmware-run handshake (WifiFirmwareHandshake = 1) and the password hand-over

Written before the code, 2026-12-26. With the value 1 the firmware runs SAE or
the 4-way handshake itself, as it does on Linux: the driver gives it the
network's password for that one join, and tells Windows that the port is
already authorized. The password comes from a user-mode helper that Windows
runs as LocalSystem. The value 0 (default) keeps everything above unchanged.
C1, F1 and the "no credential input" part of H2 describe the value 0; the
entries here are their counterparts for the value 1.

- K1. The default changes. With the value 0 the rule command 0x33 is not
  sent, a credential control is accepted, a password is asked for, or Windows
  is shown an altered beacon. Show: 0xa15/0xa16 are invalid device requests,
  no request is made, the beacon reaches Windows byte for byte.
- K2. The mode is applied by halves. 0x33 is sent although the firmware has to
  see EAPOL, or 802.1X is still advertised and joined although Windows can no
  longer run that handshake.
- K3. The request for one key management has the wrong bytes: authentication,
  key management, cipher, key length, key, TLV order, RSN body. Show:
  byte-exact requests for SAE, PSK and PSK-SHA256.
- K4. The wrong key management is chosen: PSK where the network offers SAE,
  SAE towards a network that cannot protect management frames, or one that
  the saved key cannot serve (a 64-digit key has no password for SAE).
- K5. The port opens before the firmware finished. The association event
  arrives before the handshake; only connect-complete with status 0 may open
  the port. Show: no authorize, no TR25 and no success from the event alone.
- K6. Windows is told something else than what happened: PortAuthorized does
  not match the port, or the RSN element in the association request is not one
  that belongs to the network Windows was shown.
- K7. A network is presented wrongly. A WPA3-only network stays unusable for
  Windows, a WPA2 or WPA2/WPA3 network is altered although Windows can use it
  as it is, elements behind the RSN element are damaged, or the driver itself
  forgets what the network really offers.
- K8. A weaker copy of a network is joined: a WPA2 access point with the name
  of a WPA3-only network the driver has seen gets a handshake to attack
  offline. Also after many other access points were heard before or since,
  and when the copy uses the address of the real one.
- K9. A wrong password. Must be a clean failure: no fault, no recovery, no
  open port, and the next connect works.
- K10. No helper, or one that never answers. The connect must fail within a
  bounded time, without a join command, and without holding the device lock
  meanwhile.
- K11. An answer that does not belong to the open question: wrong or old
  request id, sent twice, sent without a question, wrong size or version,
  lengths out of range, no secret in it. Refused; the open question stays open.
- K12. The password or key outlives its use: in the device context, the DMA
  command slot, the stack, pool, a record, an indication or the caller's
  buffer; after success, failure, abort and a refused answer alike.
- K13. Windows aborts, turns the radio off or stops the device while the
  driver waits for the helper. Ends at once, cancelled, no join command.
- K14. The helper's waiting request outlives the device or keeps it awake. It
  sits in a queue that is not power managed, a new one is refused once the
  device stops, and removal completes the ones still waiting.
- K15. A key message from Windows replaces a key the firmware negotiated.
  Refused, no 0x30000.
- K16. Firmware memory is captured for a crash report after a password went to
  the firmware. The suppression flag is set before the command is written.
- K17. The helper reads the wrong thing from a saved profile: another
  network's profile, a hexadecimal name, escaped characters, a protected key,
  a 64-digit key taken as a password, an enterprise or open profile, or
  damaged XML. Show: the parser on each of them.
- K18. The helper cannot get at the profile (first join of a new network, a
  per-user profile, access rights) or keeps the device open while it is being
  removed.
- K19. Windows does not accept a port the driver authorized for a WPA2
  network and disconnects, or waits for a handshake that never comes.

## M. Firmware power save

Written before the rig code, 2026-12-27. `WifiPowerSave` = 1 lets the firmware
doze on an idle link. When it may do so is decided in `CentauriWifiPowerSave.c`,
which has its own host test (`tests/run-host-tests.sh` next to the driver). These
entries are about the driver around it.

- M1. The mode is off and something changes all the same. Show: the radio is
  told to stay awake after the start and after each port open, and nothing else,
  whatever the traffic.
- M2. The mode is on and the idle radio stays awake, or is told the same again
  and again. Show: one command after the start and one after the port open.
- M3. Traffic is not noticed in one direction, or only at the next slow pass, so
  replies wait for the next beacon. Show: awake within two milliseconds of the
  first exchange, and dozing again about 400 ms after the last one.
- M4. Broadcasts, or a keepalive nobody answers, keep the radio awake. Show: no
  command in seconds of either.
- M5. The radio dozes in the middle of a transfer. Show: no command from the
  first burst until two seconds after the last frame.
- M6. A command gets in the way of a join, a handshake or a scan. Show: none
  while one of them runs.
- M7. The firmware refuses the command or does not answer it. The driver must not
  end the session or send it for ever. Show: three attempts for a refusal, one
  for silence, then none until the next link, and traffic flows.
- M8. The hold of one link is carried into the next. Show: dozing after the link
  is lost, and the mode is sent again for the new link.
- M9. The computer sleeps while the radio is held awake. The timers are stopped,
  so nobody would end the hold before the resume. Show: dozing before the driver
  goes quiet, and awake again with the first exchange after the resume.
- M10. The record or the answer to Windows says something else than what the
  firmware was told. Show: both agree with the commands, on and off.

## N. The second interface of the firmware

Written before the code, 2026-12-27. The firmware has a second interface, AWDL.
It shares the control rings, the event numbers and the receive buffers with the
station; only a byte in the control message and three bits in the receive footer
tell them apart. These entries keep its messages away from the station.

- N1. An event of the other interface is taken for one of the station: its link
  start for a finished connect, its link end for a disconnect. Show: during a
  join, during the handshake and on an open port nothing changes.
- N2. A management frame of the other interface ends up in the scan results.
  Show: the same frame is listed when it belongs to the station and not listed
  when it belongs to the other interface.
- N3. A data frame of the other interface is handed to Windows. Show: none is,
  neither while the port is closed to data nor on an open port, and the
  station's own frames next to it are.
- N4. The receive buffer of such a frame is lost, so reception stops when all
  are gone. Show: station frames still arrive after more of them than there are
  buffers.

### The memory and rings of the second interface (`WifiAwdl` = 1)

Written before the code, 2026-12-28. The second interface needs its own
completion rings (18 receive, 78 transmit, 79 other events) and more receive
buffers, which do not fit in the 16 MiB the driver has. With the setting the
driver asks for 32 MiB and opens the rings, but does not start the interface.
Off by default.

- N5. Without the setting anything changes for the firmware. Show: the same
  rings at the same places with the same sizes, 511 receive buffers, and none of
  the new rings.
- N6. The setting is on and the 32 MiB are not to be had (memory in pieces after
  a long run). Show: the driver starts with 16 MiB and the old rings, receives,
  and says so in its record.
- N7. Buffers or rings overlap each other or the firmware's own part, or end
  behind the window. Show: 2047 different buffers, all in the second 16 MiB, and
  no two open rings share memory.
- N8. The larger receive ring wraps wrongly. Show: 5000 frames arrive, in order
  and complete, and no buffer is lost.
- N9. A frame that completes on ring 18 reaches Windows, or its buffer does not
  come back. Show: none does, and the station still receives after more of them
  than there are buffers, before the keys and on an open port.
- N10. A malformed entry on ring 18 stops the ring, or its buffer is lost, or a
  buffer nobody owns is handed out. Show: the ring goes on, a known buffer comes
  back, an unknown one is not posted.
- N11. Rings 78 and 79 fill up because nobody empties them, and the firmware
  waits. Show: both take more entries than they have places.
- N12. The new rings are opened as rings of the station. Show: interface 1 in
  the message, the word that only the station's rings set stays 0, and the
  sizes, places, doorbells and interrupts are the ones written down here.
- N13. The poll that empties the station's rings leaves the new ones for later.
  Show: all three are empty a few milliseconds after an entry.
- N14. An index of a new ring is out of range, and that takes the station down, or
  the driver reads outside the ring. Show: Wi-Fi goes on without a fault, nothing
  is read, the record counts it, and the ring goes on when the index is good again.
- N15. The request for more memory fails half way and the function cannot start
  at all. Show: a refused large request is followed by one for 16 MiB, a refused
  small one ends the start, and Bluetooth asks for what it always did.
- N16. The 17th message since the firmware was loaded, the first one the new rings
  bring about, starts a new round of the message ring and is announced only half,
  as only the very first one may be. Show: the driver's own `CenMessage` sets the
  second index with every message but the first, also after 65536 of them.

### The question before the rings

Written before the code, 2026-12-28. A firmware without the second interface must
not be shown its rings. So the driver asks for the interface's start values
(command 8, on interface 1) first; the answer names how many peers it can have.

- N17. The firmware has no second interface: it refuses the question, answers
  with nothing, without the peer limit, with a limit of 0, or with an entry that
  is longer than the answer. Show: none of the new rings is opened, the station
  receives, and the record says which of these it was.
- N18. The firmware does not answer the question. Show: the start goes on after
  one and a half seconds without a fault, the station receives, the new rings
  stay closed, and an answer that comes later changes nothing.
- N19. The question goes to the station, or is asked twice, or after the rings.
  Show: one command 8 per start, empty, with interface 1 in the message, before
  the first of the new rings is opened; none without the setting or the memory.
- N20. The interface sticks, and a command of the station goes to the second
  interface. Show: every other command of a start, a join and the traffic after
  it has interface 0.

### Starting, refreshing and stopping it (`WifiAwdl` = 2)

Written before the code, 2026-12-28. With the value 2 the driver starts the second
interface on its own, as its own master: address, start, transmit ring 31, channel
sequence, frame templates, then the same values again every 3150 ms. There is no
network adapter for it and no peer yet; what this shows on hardware is that the
firmware takes the commands and that another device sees the frames. The model
refuses a command that comes in the wrong order or has a wrong entry, and counts it.

- N21. The interface starts without being asked for. Show: with 0 and with 1 there
  is no command but the question on interface 1, and ring 31 stays closed.
- N22. A command has the wrong contents or comes in the wrong order: the firmware
  refuses the start, or works with wrong values. Show: the firmware model refuses
  nothing, and the start command, the channel sequence and both templates are byte
  for byte the ones written down in the test.
- N23. The interface gets the station's address, a group address or one that
  another vendor owns; or a new one with each start, and everything that depends on
  it breaks. Show: a random, locally administered address, not the station's, the
  same after a stop and a start. Without random numbers it is not started.
- N24. The refresh is late or missing and the firmware's values run out, or it
  piles up after a pause. Show: one round of four commands every 3150 ms, 100 ms
  late at most; none during a scan, a join or a handshake, and one, not several,
  after it.
- N25. The firmware refuses a command. Show: a refused address or start ends it
  without ring 31 and without another try; a refused refresh is followed by the next
  round at its time. The station works and the record counts it.
- N26. The firmware does not answer a command of the second interface. The station
  must not lose its session, nor wait 1.5 s again and again. Show: no fault; after a
  start one stop is tried, also when it gets no answer itself; nothing more is sent to
  interface 1, not after a sleep either; the station receives.
- N27. The interface is stopped with its ring still open. Show: the ring is closed
  first, then the stop command, and the next start opens it again.
- N28. The computer sleeps, or the bus asks for quiet, while the interface runs:
  its values run out without the driver, and it comes back as something its
  neighbours no longer know. Show: it is stopped before the driver goes quiet,
  nothing is sent until the resume, then it is started in full, with both kinds of
  sleep.
- N29. The channel sequence does not follow the station, which then loses airtime or
  is never reached by a peer. Show: with the station on the lower channel of a
  5 GHz pair, that channel except in slot 8, on 2.4 GHz only its channel, else 6 and
  149; the change is sent at the next pass of the poll, once. A refused change
  leaves the old sequence in the next refresh.
- N30. The start values of the firmware are missing, short or longer than expected.
  Show: the interface starts with the driver's own values for what is missing, and
  nothing behind an entry is read.
- N31. The country in the templates is not the station's. Show: it is, and it is
  what the station uses at that moment.
- N32. The firmware may not save power on the station's link while the second
  interface runs: nobody has measured both together. Show: with `WifiAwdl` = 2 the
  radio stays awake whatever `WifiPowerSave` says.
- N33. The second interface makes the firmware halt, the driver restarts it, starts
  the interface again and it halts again, until the bus gives up and Wi-Fi is gone.
  Show: after a fault since the driver began to start the interface, the value in the
  registry is 1, so the restart comes up without it; any other fault changes nothing.
- N34. The record says something else than what happened, or is not written because
  there is no link. Show: running, starts, rounds, refused commands and the last error
  agree with the model; without a link the registry has it too, at once when the
  interface is given up and every 10 s while it runs. A start says only that the
  firmware took the commands; what it reports about the interface and the frames of
  neighbours are counted, and not taken for the station's.
- N35. The firmware halts at the stop command, on the way to sleep. Nobody looks at the
  session any more, and after the resume Wi-Fi is dead without a restart. Show: with
  both kinds of sleep the resume asks for the restart, and the value is 1.

Written before the code, 2026-12-28, after measurements on Linux: while the interface
runs a scan never completes and misses channels 1 and 11, and a join on 2.4 GHz outside
the sequence is refused after a second. The model does the same.

- N36. Windows scans while the interface runs: the scan ends after 8 s with an error,
  networks are missing, and a completion with a status the driver does not expect takes
  the session down. Show: the interface is stopped before the first scan command, with
  and without a link; the scan completes; then the whole start, once. When the stop gets
  no answer the scan runs all the same.
- N37. A network on 2.4 GHz cannot be joined, because the interface runs on other
  channels until there is a link. Show: before a join there it is stopped, and started
  afterwards with the station's channel, or as before when the join fails. A join on
  5 GHz leaves it running.

Written before the code, 2026-12-28, after the first run on the chip: with nobody
known nearby the interface received about 11 management frames a second.

- N38. The firmware hands up the frames this Mac sent itself, and they are taken for a
  neighbour's: the record shows neighbours that do not exist, and code that reads them
  later follows itself. Show: a frame from the interface's own address or the station's
  counts as ours, any other as foreign, one that cannot be read as neither; a header that
  names a wrong length, a frame cut short, another kind of frame and a sender that is no
  address are survived; the record has length, kind and sender (ours or not) of the first
  four that are not foreign and of the first four that are, and no address.

## O. More receive buffers (`WifiRxLarge` = 1)

The Linux driver gives the firmware 2047 receive
buffers, this one 511. The layout with 2047 exists for the second interface (N7); this
setting uses it for the station alone. Off by default.

- O1. The buffers lie in the firmware's part or over a ring, or the bus has only 16 MiB
  and the driver uses the larger layout all the same. Show: 2047 buffers in the second
  16 MiB with the setting; the old 511 without it, and with it if 16 MiB is all there is.
- O2. The setting wakes something of the second interface. Show: none of its rings, not
  the question for its start values, no record of it.
- O3. Buffers are lost or frames change places when many wait at once. Show: 700 frames
  that arrive while Windows takes none all come through in order with 2047 buffers; with
  511 the firmware runs out, what it could keep comes through in order, and afterwards
  every buffer is back.
- O4. Nobody can tell whether 511 are too few on a real network. Show: the record has the
  number of buffers, the size of the memory, the most that waited at once, and how often
  half and all of them did.

## L. Interrupts from the bus

Written before the rig code, 2026-12-27. The bus side and the whole list are in
`drivers/AppleCentauriCommon/BUS.md` (I1-I13); these are the entries this rig
can show. With interrupts the driver looks at the rings when it is told to, so
everything that used to be found "at the next tick" has to be announced. Every
scenario of this file therefore runs twice: with a bus that has no interrupt,
and with one that passes them on. In the second run Windows' packet queues
sleep until they are notified, as NetAdapterCx does, and timers have due times.

- L1. No interrupt, or a bus driver that does not know them. The radio must
  poll as before. Show: a pass per millisecond, and the record says so.
- L2. With interrupts the idle radio still polls. Show: about ten passes a
  second, before and after an association.
- L3. A received frame, a transmitted one or a firmware event waits for the
  slow safety pass. Show: each is handled within a millisecond, also with the
  display off.
- L4. A full transmit ring. Frames left in Windows' ring stay there after the
  completions, or the driver spins while nothing completes. Show both.
- L5. A completion or a frame arrives after a queue looked and before it is
  armed. Its interrupt is spent. Show: handled within a millisecond.
- L6. Windows has no receive buffers. The driver must not spin, must not take
  the waiting frame for a lost interrupt, and delivers it with the next buffer.
- L7. The line dies. The safety pass finds the work, and after three such
  passes without any interrupt the radio polls every millisecond again.
- L8. Work is announced while the poll runs. Its own next start, 100 ms away,
  must not overrule that.
- L9. The interrupt fires while the device stops or after it. Show: nothing is
  registered any more once the device has stopped.
- L10. A doorbell held back for coalescing is never rung. Show: rung within a
  millisecond, also with the display off.
- L11. A late interrupt races with giving the interrupt up and writes `IrqLive`
  back to 1 after `IrqOff` is set, stranding the adapter. Show: fallback
  unregisters and drains the callback before clearing `IrqLive` and setting
  `IrqOff`, leaving polling active.
- L12. `WifiDataTimer` skips re-arming (e.g. concurrent display-off or `IrqLive`
  becoming 1 mid-pass) while leaving `DataTimerFast` stuck at 1, blocking later
  coalesced doorbells and queue wakes. Show: `DataTimerFast` is cleared whenever
  the timer is not re-armed, and coalesced doorbells still ring afterwards.
