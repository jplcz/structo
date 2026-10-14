# RPMB simulator

`structo::sim::rpmb` (`include/structo/sim/rpmb/rpmb.hpp`) is a **packet-level** model of a Replay Protected Memory
Block controller (eMMC / UFS). It consumes and produces 512-byte JEDEC RPMB frames; it has no transport (no
CMD23/25/18 sequencing, no UPIU). Storage is a byte span you provide (no allocation inside the model; size = span size); authentication is HMAC-SHA-256 via
mbedTLS. This is a user-space component (allocates, needs mbedTLS) and is not in the header-check set.

## Build
Tests (`jplcz_structo_sim_rpmb_tests`) fetch mbedTLS v3.6.7 from GitHub via FetchContent and link `mbedcrypto`.
Disable with `-DJPLCZ_STRUCTO_FETCH_MBEDTLS=OFF`. In your own project link any mbedTLS providing `mbedtls/md.h`.

## Usage
```cpp
structo::sim::rpmb dev;                                    // non-copyable, non-movable
// Backing store owned by the caller, must outlive `dev`; its size is the partition size, rounded down to
// 256-byte blocks (1..65536 blocks). try_init zeroes it.
static std::uint8_t backing[128 * 1024];
// max_blocks: largest block count accepted per write/read request.
(void)dev.try_init(backing, structo::sim::rpmb_config{.max_blocks = 32});

// Simulator back door (what a secure element would do at provisioning time): install / read / forget the key.
(void)dev.try_set_key(my_32_byte_key);                 // exactly 32 bytes, replaces any existing key
(void)dev.try_get_key(key_out_32);                     // not_found while unprogrammed
dev.clear_key();

// One operation = request frames in, response frames out. Returns the number of response frames.
structo::sim::rpmb_frame req, resp;
req.set_req_resp(structo::sim::rpmb_req::read_counter);   // request type
req.set_nonce(my_nonce_16_bytes);                          // echoed back; guards against replayed responses
auto n = dev.transact({&req, 1}, {&resp, 1});              // result<size_t>
// resp.write_counter(), resp.key_mac() (HMAC over resp.hashed()), resp.result()
```

## Rule set
**Frame** (big-endian): MAC @196 (32), data @228 (256), nonce @484 (16), write counter @500, address @504 (in
256-byte units), block count @506, result @508, request/response type @510. The MAC covers bytes 228..511 of every
frame of the operation, concatenated (`rpmb_frame::hashed()`), keyed with the programmed 32-byte key; it sits in the
**last** frame.

| Request | Frames in | Frames out | Behaviour |
|---|---|---|---|
| `program_key` (1) | 1, key in the MAC field | 0 | Succeeds once; a second attempt → `general_failure`. Outcome via `read_result`. |
| `read_counter` (2) | 1 | 1 | Nonce echoed, counter + MAC. No key → `key_not_programmed`, no MAC. |
| `write_data` (3) | `block_count` | 0 | Check order: count 0 / > `max_blocks` / too few frames → `general_failure`; no key → `key_not_programmed`; range → `address_failure`; counter 0xFFFFFFFF → `write_failure`; MAC → `auth_failure`; counter mismatch → `counter_failure`; injected fault → `write_failure`; else store and counter++. Outcome via `read_result`. |
| `read_data` (4) | 1 (address, count, nonce) | `block_count` | Counter + nonce + address in every frame, MAC in the last. Errors give 1 frame with `result` set. |
| `read_result` (5) | 1 | 1 | Response type, result, address (and for writes the new counter + MAC) of the last write-type request; `general_failure` if none pending. |

Response type = request type << 8. Result bit 7 (`rpmb_counter_expired`) is set once the counter hits 0xFFFFFFFF.
`transact` errors (device untouched): `not_initialized`, `invalid_argument` (empty request / unknown type),
`capacity_exceeded` (response span too small), `io_error` (HMAC backend failure). Protocol failures are in-band.

## Test hooks
`inject_write_failure(true)` (one shot), `set_write_counter()`, `try_peek()` (raw read), `try_poke()` (tamper),
`factory_reset()`, and the key accessors `try_set_key()` / `try_get_key()` / `clear_key()`.

## Limits
No partitions (single RPMB region), no reliable-write/CMD sequencing, no UFS UPIU or secure-protocol wrappers, no
power-loss modelling, no persistence (storage is whatever span you pass), no wrong-key lockout. The key is stored in plain
memory, as the sim has no secure element.

## MMC command layer (`sim/rpmb/mmc_rpmb.hpp`)
`structo::sim::mmc_rpmb` sits in front of `rpmb` and speaks eMMC commands. Data stages are 512-byte blocks, i.e.
`rpmb_frame`s; no CRC/clock/DAT-line modelling.

```cpp
structo::sim::rpmb core;                               // initialised as above
structo::sim::rpmb_frame reply_buf[32];                // holds the pending response between CMD25 and CMD18;
                                                       // >= core.max_blocks() frames (caller-owned, no allocation)
structo::sim::mmc_rpmb card(core, reply_buf);

using structo::sim::mmc_cmd;
// CMD6: EXT_CSD[179] (PARTITION_CONFIG) = 3 selects the RPMB partition.
(void)card.try_command({mmc_cmd::switch_, structo::sim::mmc_switch_arg(179, 3)}, {}, {});
// CMD23 (count | reliable-write bit) + CMD25 (request frames in)...
(void)card.try_command({mmc_cmd::set_block_count, 1u | structo::sim::mmc_reliable_write}, {}, {});
(void)card.try_command({mmc_cmd::write_multiple, 0}, {&req, 1}, {});
// ...then CMD23 (count) + CMD18 (response frames out). r->r1 is the R1 card status.
(void)card.try_command({mmc_cmd::set_block_count, 1}, {}, {});
auto r = card.try_command({mmc_cmd::read_multiple, 0}, {}, {&resp, 1});
```

| Command | Rule |
|---|---|
| CMD6 | Only access mode "write byte". `PARTITION_CONFIG[2:0]`: 0 (user) or 3 (RPMB), else `switch_error`. A switch drops the pending CMD23 and response. |
| CMD8 | Returns an EXT_CSD-like block: `[168]` RPMB_SIZE_MULT (128 KiB units), `[179]` partition config, `[222]` max reliable-write blocks. |
| CMD12 | Cancels the pending CMD23. |
| CMD13 | Returns R1 with the error bits accumulated since the last CMD13, then clears them. |
| CMD23 | RPMB partition only (else `illegal_command`); count 0 → `block_len_error`. Applies to the next CMD18/CMD25 only. |
| CMD25 | Needs CMD23 with the reliable-write bit (else `illegal_command` / `card_error`), enough input frames (else `block_len_error`). Runs `rpmb::transact`; the response is kept for CMD18. |
| CMD18 | Needs CMD23 and a pending response; count must equal the response frame count (`block_len_error`), nothing pending → `card_error`. One response, read once. |

Protocol violations are reported in R1 (`illegal_command`, `block_len_error`, `card_error`, `switch_error`);
`try_command` fails only with `not_initialized` (core has no storage) or `io_error` (HMAC backend). Not modelled:
boot/GP partitions, CMD17/24 user-area data, CMD13 state machine beyond "transfer", timing.

## eMMC chip simulator

`sim/rpmb/emmc_chip.hpp` models a complete eMMC device at command level: the identification state machine, the
CID/CSD/EXT_CSD registers, a user area, two optional boot partitions and the RPMB partition (backed by the `rpmb` core
above). Commands run instantly; CRC, clocking, DAT lines and busy signalling are not modelled. Data stages are byte
spans of whole 512-byte blocks (`emmc_chip::try_command(cmd, data_in, data_out)`). Neither copyable nor movable.
Sector (high-capacity) addressing only.

### Rules

| Rule | Behaviour |
| --- | --- |
| Memory | All areas are caller-owned spans, sizes rounded down to 512-byte blocks and zeroed by `try_init`. `boot` must be two equal-sized spans or both empty. RPMB staging buffers need ≥ `rpmb_max_blocks` frames each. Violations → `invalid_argument`. |
| States | idle → (CMD1) ready → (CMD2) ident → (CMD3) stby ↔ (CMD7, RCA match) tran. CMD0 works anywhere and resets state, RCA (1), partition selection, bus width, timing, sticky errors, CMD23 and erase state. |
| R1 | `CURRENT_STATE` shows the state *before* the command. Errors appear in R1 and accumulate until CMD13 returns and clears them. |
| Wrong state | A command not allowed in the current state → `illegal_command`. CMD1 (idle/ready), CMD2 (ready), CMD3 (ident/stby, RCA ≠ 0), CMD9/10 (stby, RCA match), CMD13 (stby/tran, RCA match); everything else needs tran. |
| CMD1 / CMD2 / CMD9 / CMD10 | `reply.ocr` = `0xC0FF8080`; CID/CSD come in `reply.long_resp` (most significant word first). |
| CMD6 | Access modes 1/2/3 on EXT_CSD 179 (`PARTITION_CONFIG`: 0 user, 1/2 boot, 3 RPMB), 183 (bus width), 185 (HS timing). Anything else, or a boot partition without boot memory → `switch_error`. Partition selection is volatile (cleared by CMD0) and drops a pending CMD23/RPMB reply. |
| CMD8 | EXT_CSD: SEC_COUNT [212..215], REV [192]=8, RPMB_SIZE_MULT [168], BOOT_SIZE_MULT [226], REL_WR_SEC_C [222]. |
| CMD16 | Only 512 is accepted, otherwise `block_len_error`. |
| CMD17/18/24/25 | On user/boot: block address in the argument; out of range → `address_out_of_range`; short data span → `block_len_error`. CMD23 sets the count for the next multi-block command; without it the span length decides. |
| RPMB partition | CMD17/24 are illegal. CMD25 needs CMD23 with the reliable-write bit (otherwise `card_error`) and runs the request through `rpmb::transact`; CMD18 needs CMD23 with the exact response frame count and returns the response once. |
| CMD35/36/38 | Erase (user/boot only): start then end then erase; missing step → `erase_seq_error`, start > end → `erase_param`, out of range → `address_out_of_range`. Erased bytes are 0. |
| Failures | `try_command` fails only with `not_initialized` or `io_error` (HMAC backend). |

Backdoors: `chip.rpmb_core()` exposes `try_set_key`, `try_get_key`, `clear_key`; `state()`, `rca()`, `partition()`,
`bus_width()`, `hs_timing()` inspect the card. To exempt nothing is needed: there are no lint switches; the only
opt-out is not using the boot partitions (`cfg.boot = {}`).

### Example

```cpp
static std::uint8_t user[4 * 1024 * 1024];   // user data area
static std::uint8_t boot_a[128 * 1024];      // boot partition 1
static std::uint8_t boot_b[128 * 1024];      // boot partition 2 (same size as boot 1)
static std::uint8_t rpmb_mem[128 * 1024];    // RPMB store
static structo::sim::rpmb_frame req[32], rsp[32]; // RPMB staging, >= rpmb_max_blocks each

structo::sim::emmc_chip chip;
structo::sim::emmc_chip_config cfg;
cfg.user = user;
cfg.boot = {boot_a, boot_b};
cfg.rpmb_storage = rpmb_mem;
cfg.rpmb_request = req;
cfg.rpmb_reply = rsp;
(void)chip.try_init(cfg);

using structo::sim::mmc_cmd;
// Enumeration the way a real driver does it: idle -> ready -> ident -> stby -> tran.
(void)chip.try_command({mmc_cmd::go_idle_state, 0}, {}, {});
(void)chip.try_command({mmc_cmd::send_op_cond, 0x40ff8080}, {}, {});   // arg = host OCR/access mode
(void)chip.try_command({mmc_cmd::all_send_cid, 0}, {}, {});            // reply->long_resp = CID
(void)chip.try_command({mmc_cmd::set_relative_addr, 1u << 16}, {}, {}); // RCA in bits 31:16
(void)chip.try_command({mmc_cmd::select_card, 1u << 16}, {}, {});       // -> transfer state

// Single-block write to user block 100 (arg = block number, data_in = exactly one block).
(void)chip.try_command({mmc_cmd::write_block, 100}, block_512_bytes, {});

// Switch to boot partition 1 (EXT_CSD[179] = 1), then read its block 0.
(void)chip.try_command({mmc_cmd::switch_, structo::sim::mmc_switch_arg(179, 1)}, {}, {});
(void)chip.try_command({mmc_cmd::read_single, 0}, {}, out_512_bytes);

// RPMB: provision the key from the test side, select partition 3, then exchange frames as bytes
// (CMD23 with the reliable-write bit + CMD25 for the request; CMD23 + CMD18 for the response).
(void)chip.rpmb_core().try_set_key(key32);
(void)chip.try_command({mmc_cmd::switch_, structo::sim::mmc_switch_arg(179, 3)}, {}, {});
```
