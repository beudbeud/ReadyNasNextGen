# X-RAID volume expansion under RAIDiator 4.1 (ReadyNAS Duo v1): specification

Read-only research, Nov. 2026. Goal: reproduce under Linux 6.18 an expansion
whose on-disk result RAIDiator accepts. Complements docs/XRAID-FORMAT.md §4.5;
the 6.18 implementation is described in docs/XRAID.md §6.

Sources (paths relative to `tools/raidiator-bench/work/sysroot` unless stated):

- **[xp]** `frontview/bin/expand_xraid` (Perl that writes the shell script `/tmp/Expand_XRAID`)
- **[rc3]** `etc/init.d/rc3`; **[eo]** `frontview/bin/expand_online`; **[sa]** `etc/hotplug/sata.agent`; **[vs]** `frontview/bin/volumescan`
- **[dec]** decompiled `padre_io`, the local decompilation (not distributed), functions:
  `dj_raid_cmd.c`, `dj_raid_create.c`, `startstop_DJ_RAID.c`, `idedisk_capacity_2.c`, `add_drive.c`,
  `dj_do_check.c`, `dj_do_recovery.c`, `dj_raid_check_sb.c`, `send_scratch_cfg.c`, `padre_do_rw_disk.c`,
  `get_free_drives.c`, `get_expandable_bitmap.c`, `xraid_status_read_proc.c`. Read for interoperability
  only; described in my own words.
- **[q]** RAIDiator's own `sfdisk` run under QEMU user mode on sparse image files, plus Frontview's `_align_sector`/`_mb_to_sector` run under QEMU.
- **[fmt]** `docs/XRAID-FORMAT.md` (already validated facts).

Certainty: **sure** (code read directly, or real bytes / two sources), **likely** (one source,
consistent), **uncertain**.

---

## 0. Summary

On a 2-disk Duo the only real expansion is **vertical, in place, in two boots**:

1. Both disks are replaced one at a time by larger ones (hot swap under RAIDiator: each larger disk is
   fully erased, then rebuilt). Replacing the second one raises the header size `0x20` to the smaller
   of the two new visible sizes; `l_size` (`0x48`) stays at the old value.
2. **Boot 1** (`rc3` → `expand_xraid` → `/tmp/Expand_XRAID`): `X_RAID_EXPAND` stops the array,
   **regenerates the whole superblock from zero**, recomputes **section 1's length from the new V**
   (no section appended), restarts the array, marks section 1 in sync and section 0 out of sync (a
   2 GB resync follows). Then `sfdisk` on the **base** disk enlarges the extended `p3` up to the
   new V and appends a **new logical partition of type 8e** after `p5` (`p6` if Frontview keeps the
   empty p4 slot, layout A; otherwise the old PV becomes primary p4 and the new one `p5`, layout B: §4). The script waits for the section 0
   sync, touches `/.os_inplace_expansion` and asks for a reboot.
3. **Boot 2** (`rc3` → `expand_xraid`, second branch): `pvcreate` on the new partition, `vgextend c`,
   `lvextend /dev/c/c -l +N` (N keeps the snapshot reserve unchanged), then `resize2fs`: offline right
   away, or online after the mount through `/.os_online_expansion` → `expand_online` if the fs is ext3
   with `resize_inode`.

---

## 1. Scenarios and triggers (Q1)

### 1.1 (a) Vertical expansion: both disks replaced by larger ones — the only expansion on a Duo

| Item | Detail | Source, certainty |
|---|---|---|
| Disk replacement | hot plug → `sata.agent` `add` → two-disk X-RAID with the channel listed: `X_RAID_ADD_NO_INIT <chn>` | [sa]:263-268, sure |
| Larger disk erased | `X_RAID_ADD*` → `add_drive(id, 1)` → disk init thread. In the init thread, when the new disk's computed V (`org_size`) is larger than the header size, the disk goes through the erase path (SECURITY ERASE, or "slow init" zero-fill if that fails); a disk of the same size only gets sectors 0–1 cleared ("Put drive into channel %d, without erase"). Then a blank `WGan` superblock with `minor_version` = `drives_not_erased` (always 0 on the paths seen), then `add_drive` proper, then the rebuild. `skip_S_E_command` is set from the command length (> 10), so it holds for both `X_RAID_ADD n` and `X_RAID_ADD_NO_INIT n`; it only spares **same-size** disks, a larger one jumps to the erase path anyway | [dec] dj_raid_cmd.c:420-428, add_drive.c (do_init branch), dj_do_check.c:198-227 (erase path label, `security_erase_prepare/unit`), 298-327 (size check jumps there), 335-345 (slow zero-fill on failure), 459-472; [fmt] §4.5. Sure (as decompiled) |
| Header size grows | `add_drive`: entry `+0x58` = computed V of the new disk; header `0x20` = **minimum of `+0x58` over all entries with `present` ≠ 0**. After the 1st replacement: min(new, old) = old V. After the 2nd: min(new1, new2) > old V. `l_size` and the sections are **not** touched. Saved on disk with the "rebuild over" superblock write | [dec] add_drive.c (loop over present entries after `ctime` update); [fmt] §4.2. Sure |
| Trigger | **only at boot**: `rc3` runs `expand_xraid` then `sh /tmp/Expand_XRAID` when `/proc/xraid/configuration` exists and no fsck problem (`fsck_needed` = 0). It runs **after** the fsck, **before** `mount -a` (so `/c` is not mounted; the root, section 0, is) and after `vgchange -a y` | [rc3]:227-231 (expand), ~104 (vgchange), ~255 (mount), sure |
| Not triggered by | the end of the second rebuild (`xraid_sync_finished` does not call it); `AUTOMATIC_VOLUME_EXPANSION=1` in `/etc/default/services` is **not read by any script** (maybe only by Frontview's UI) | [sa]:368-390; grep over etc/ and frontview/bin, sure for the scripts; Frontview UI uncertain |
| Preconditions checked by `expand_xraid` (stage 1) | X-RAID running; no `/.os_addon_expansion`; `RAID_REBUILD::sync` = 0; no faulty disk to resync (`perform_disk_sync`, else it spools a re-add and exits); `LOGICAL_DRIVE:1 status` "redundant" (or a fake channel); no "new" disk; no `/.os_inplace_expansion`; **header size − lsize ≥ 60 GiB** (125,829,120 sectors; 1 GiB = 2,097,152 if `FORCE_EXPANSION`) for `X_RAID_EXPAND` to be spooled; then **smallest `r_size` − lsize ≥ 60 GiB** (else `die`); largest free gap on the base's table ≥ 60 GiB (else `die`); no snapshot LV (`check_for_snapshot`, else `die`) | [xp]:65-124, 284-375, 1066-1081; `_mb_to_sector(1024)` = 2,097,152 run under QEMU [q]. Sure |
| Precondition checked by the driver | `X_RAID_EXPAND` refuses ("Could not expand since array is not in OPT") when `failed_disks` ≠ 0, or `nr_disks` = `working_disks` + 1, or `nr_disks` = 0: **the array must be complete (2/2)** | [dec] dj_raid_cmd.c:600-612, sure |
| `r_size` | the disk's own computed V (`org_size[chn]` = `idedisk_capacity_2(N)`, refreshed at each start and by EXPAND), not `+0x58` | [dec] xraid_status_read_proc.c:149-155, startstop_DJ_RAID.c (org_size loop), sure |

### 1.2 (b) One-disk X-RAID getting a second disk: redundancy, not expansion

- `sata.agent`: if `fake` > 0 → `X_RAID_REPLACE <fake-1> <chn-1>` then `X_RAID_ADD_NO_INIT <chn-1>`:
  the new disk becomes the mirror and is rebuilt. [sa]:250-256, sure.
- `expand_xraid`'s `perform_disk_sync` does the same at boot if the fake mirror is still "faulty"
  (`X_RAID_REPLACE`, `X_RAID_CLEAR_SECTOR chn 0 2`, `X_RAID_ADD chn`). [xp]:876-992, sure.
- The empty bay of a one-disk X-RAID is the fake entry (`present` 1), so it is never a "new disk";
  `X_RAID_EXPAND` would refuse anyway (`nr_disks` = `working_disks` + 1). Header size stays the fake
  entry's size (old V). [xp]:994-1063, [dec] dj_raid_create.c:173-178, dj_raid_cmd.c:606. Likely.
- The "new disks" branch of `expand_xraid` (`X_RAID_DRIVE_INIT`, `WGan`, `expandable_bitmap`,
  partition the new disk like the others, `pvcreate`/`vgextend` on its `p5`, section 1 becomes RAID 4
  when more than 2 drives) is for 4-bay models (NV/NV+), never reached on a full Duo. [xp]:129-283,
  [dec] dj_raid_cmd.c:660-666 (level 4 when > 2 devices). Sure for the Duo.

### 1.3 (c) `expand_online`

Not a scenario of its own: it is the **deferred online `resize2fs`** of stage 2 (and of the
"new disks" path). `rc3` starts it in background at the very end of the boot if `/.os_online_expansion`
exists; it runs `resize2fs -pf /dev/c/c` on the mounted fs, then removes `/.os_expansion_*`,
`/.os_addon_expansion`, `/.os_inplace_expansion` on success. [rc3]:567, [eo]:1-28, sure.

---

## 2. Stage 1 in execution order (boot 1)

The spool file `/tmp/Expand_XRAID` is built by Perl, then executed by `rc3` with `sh`
(`set -x` style debug: `$DEBUG = 1`). Order of its content [xp]:

1. `error=0`, `diskcache 1` (always appended by `new_disks_detected`). [xp]:55, 1056.
2. `expand_xraid()` block, guarded by `error` = 0: `diskcache 1`; `echo X_RAID_EXPAND >
   /proc/xraid/user_command`; `sleep 2`; `echo X_RAID_SYNC > …`; `sleep 2`; if
   `RAID_REBUILD::sync=1` is absent → `error++` ("no sync"). [xp]:1277-1301, sure.
3. `blink_expand`, `/.os_status` = EXPAND, LCD "Expanding...". [xp]:377-381.
4. For each non-parity disk (on the Duo: **the base only**): `sfdisk -uS --force /dev/hdX` with the
   new table (§4), then `pvremove -f /dev/hdX<n>` (n = 6 in layout A, 5 in B). **Not guarded by `error`**: it runs even if
   `X_RAID_EXPAND` failed (see §6). [xp]:383-433, sure.
5. Wait while `:sync=1` and the sync position < 4,608,001 sectors, at most 300 s. [xp]:441-453, sure.
6. Log + mail "Volume expansion requires reboot / first stage done"; `touch /.os_inplace_expansion`.
   [xp]:455-460, sure.
7. `quit()`: `cat /proc/partitions`; `blockdev --rereadpt` on each disk (fails: p1 and p5 are busy,
   hence the reboot); `diskcache $DISKCACHE`; `killall blink_expand`; `vgscan`; `volumescan`; LCD;
   `/.os_status` = BOOT. [xp]:1670-1697, sure.

The user must reboot. The reboot stops the array cleanly: the in-memory superblock (with the new
`p_table` and, if the sync ended, section 0 in sync and the mirror online) is written then.

### 2.1 What `X_RAID_EXPAND` does in the driver

Step by step ([dec] dj_raid_cmd.c:600-777 unless stated):

1. OPT check (§1.1).
2. `get_free_drives`: lists present "true" drives; drives without a table entry are "new". For each
   new one, reads its superblock; if magic = `WGan`, `drives_not_erased` = its `minor_version`
   ("READ erased flag"). **On the Duo vertical case there is no new drive**: `drives_not_erased` keeps
   its last value, 0 on every path seen ([dec] dj_do_check.c:337, 427, 434). Likely 0.
3. Saves the running superblock (`dj_raid_cod_scratch`) into `dj_raid_cod_r` (the "old config"), and
   the `p_table` (`+0x18`, 64 bytes) of each table entry into `dj_partition_table`. Sure.
4. `last_word` = 3; **stop** the array (`startstop_DJ_RAID(0,0)`), see §2.3. Sure.
5. **Zeroes the in-memory superblock and all per-disk copies** (0x24E0 bytes and 8 × 0x24E0). Sure.
6. `preserv_disk_size_for_expand` = 1 (§3.2). For each section `l` = 0..6 alive in the old config:
   builds `X_RAID_CREATE l:<old parity>:<old start>:<old nr_sects>:<old raid>` and calls the create
   routine with `the_base` = old section base + 10. On a Duo the level stays 1 (level 4 only with
   more than 2 drives and `l` > 0). If one create fails → failure path (§6). Then flag back to 0.
   Sure.
7. If `drives_not_erased` = 0: every alive section `inited` = 1, `init_mark` = 0 (in the working copy
   and every present disk's copy). Then, **unconditionally**: section 0 `inited` = 0 and
   `init_mark` = 0, in the working copy and every present disk's copy (lines ~722-740). Sure.
8. "Expand ok, will write to COD."; `last_word` = 0; refreshes `org_id`/`org_size`/`org_sizR` per
   channel (r_size); **start** the array (`startstop_DJ_RAID(1,0)`), see §2.3. Sure.

### 2.2 The create routine on a zeroed superblock ([dec] dj_raid_create.c)

First call (section 0): magic ≠ `WGao` → "Create a new DJ_RAID":

| Field | Value written | Line |
|---|---|---|
| `0x000` magic | `WGao` | 114 |
| version | major 0, minor 1 (patch 0 from the zeroing) | 117, 119 |
| `0x01C` level | 1 | 115 |
| `0x018` ctime | **now** (`current_kernel_time`) | 120-124 |
| `0x030` parity | old parity (from the command) | 113 |
| `0x031` ext_cmd | `get_cmd_type()` (1 if all LBA48) | 116-118 |
| disk table | rebuilt by scanning channels in order (§2.2.1) | 125-145, 254-287 |
| `0x020` size | min of the members' computed V | 278-279 |
| `0x024`/`0x028` | nr_disks = raid_disks = members found (2) | 269-277 |
| counters | active = working = raid_disks − 1 = **1**, failed 0, spare 0, state 0 | 146-154 |
| `0x014` set_uuid0 | NAS MAC tail; set_uuid1..3 = 0 | 150-153 |
| `0x080` utime | 0 (from the zeroing) | — |
| `0x032` base | from section 0's base (`the_base` − 10) | 161-165 |
| `0x033` fake | 0 (mirror present) | 173-178 |

Every call (sections 0 then 1), on scratch slot 7 then copied into slot `l`:

- `+0x01` number = l, `+0x02` base, `+0x03` parity, `+0x05` raid = 1, `+0x06` alive = 1,
  `+0x10` start = **old start**, `+0x18` nr_sects = old nr_sects, **except section 1**:
  `nr_sects = size − section0.nr_sects − 2` with `size` = the **new** header V (lines 157-160).
  `+0x04` channel_image is 0 here (slot 7 zeroed at line 67) and recomputed by
  `get_channel_images`, which `dj_raid_check_sb` calls (run at start). Likely.
- `disks[parity].p_drive` = 1, `disks[base].b_drive` = 1 (167-169).
- `disks[parity].state` = **8 (ready)** because the command is `X_RAID_CREATE`, not `_NOSYNC`
  (180-187). Sure.
- `layout` = number of alive sections, `l_size` = sum of their `nr_sects` (188-200). Sure.
- `fill_disk_id()` (diskid of every member from the current IDENTIFY) and `send_scratch_cfg()`
  (copies the working superblock to each present disk's copy and fills each disk's `this_disk`
  with its own entry). Sure.
- All alive sections: `init_mark` = 0, `inited` = 0 (NOSYNC false) in working + per-disk copies
  (205-238); then overridden by §2.1 step 7.

The slot copy uses a length of 0x100 in the decompilation (slot 7 + the zero area after it), i.e. it
also clears the slots after `l`; harmless since sections are re-created in increasing order.
Uncertain (possibly a decompiler length).

#### 2.2.1 Disk table rebuild (per present channel, in channel order SATA 0, SATA 1)

Entry zeroed (128 bytes), then: `p_table` (`+0x18`) = the saved `dj_partition_table` (old MBR copy,
zeros for the mirror), `c_chn` (`+0x02`) = channel, `number` (`+0x03`) = `raid_disk` (`+0x0C`) =
order of discovery (SATA 0 → 0, SATA 1 → 1: unchanged on the real NAS), `major` (`+0x07`),
`minor` (`+0x0B`), `state` 1, `present` 1, `size` (`+0x58`) = `idedisk_capacity_2(N)` with the
preserve flag on. Then the mirror's state becomes 8 as above. Sure ([dec] dj_raid_create.c:254-287).

### 2.3 Superblock writes during `X_RAID_EXPAND` ([dec] startstop_DJ_RAID.c)

| Moment | What is written | Copies |
|---|---|---|
| Stop (`last_word` = 3) | the **old** configuration, `state` bit 0 = 1 (clean), on every present disk | **current only** (the "Update backup SB" step needs `last_word` = 0). Sure |
| Start (`last_word` = 0) | the **new** configuration, `state` bit 0 = 0; counters checked by `dj_raid_check_sb` (mirror state 8 → ready 1, work 1, failed 0: they stay 1/1/0); set_uuid0 = MAC | **current, then backup** ("Update backup SB"), every present disk. Sure |
| End of the section 0 sync | mirror state 1, active/working 2, `inited` of section 0 = 1, `this_disk` refreshed on the target | every member, channel order, current then backup ([fmt] §4.2). Sure |
| Reboot | clean bit 1, `WGam`, and the in-memory **`p_table` updated by `sfdisk`** (§4.2) | current then backup. Sure |

Within each copy pair the "bis" copy is written first ([fmt] §4.2).

The sync started by the start (and `X_RAID_SYNC`) copies **only sections with `inited` = 0**
(section 0, 4,096,000 sectors) from the base to the state-8 mirror: [dec] dj_do_recovery.c:340-352
(a section with `inited` ≠ 0 is skipped unless `force_init`). Sure. Section 1, including the new
area, is **not copied**: it is declared in sync because both larger disks were erased (zeroed) when
they were added (§1.1). The `sync_sector ≥ 4,608,001` wait in stage 1 matches a sync of section 0
only.

---

## 3. Superblock arithmetic (Q2)

### 3.1 Final values (after the section 0 sync and a clean stop)

With V' = min over members of the computed V of each disk:

| Offset | Before | After |
|---|---|---|
| 0x018 ctime | old | time of `X_RAID_EXPAND` |
| 0x020 size | V' already (set by the 2nd replacement) | V' |
| 0x048 l_size | V_old − 2 | **V' − 2** |
| 0x084 state | 1 | 1 (0 while running) |
| 0x088..0x094 | 2/2/0/0 | 1/1/0/0 right after EXPAND, **2/2/0/0** after the section 0 sync |
| 0x100 layout | 2 | 2 (**no section appended**) |
| disk `+0x10` state | 1/1 | mirror 8 then 1; base 1 |
| disk `+0x18` p_table | old MBR | base: **new MBR** 0x1C0-0x1FF (§4.2); mirror zeros |
| disk `+0x58` size | V of each disk | recomputed V of each disk (§3.2) |
| section 0 | 32 / 4,096,000 | unchanged; `inited` 0 → 1; `init_mark` 0 |
| section 1 `+0x10` start | 4,096,032 | 4,096,032 |
| section 1 `+0x18` nr_sects | V_old − 4,096,002 | **V' − 4,096,002** (ends at V' + 30) |
| section 1 inited / init_mark | 1 / stale value | 1 / **0** |
| sections `+0x04` dmap | 3 | 3 once recomputed (likely) |
| 0x1460 this_disk | own entry | own entry (refreshed) |
| 0x14E0 diskid | members | refilled from the current IDENTIFY data |
| 0x080 utime, set_uuid1..3, size_hi, l_size_hi, events… | 0 | 0 (rebuilt from zero) |

The "+30" overshoot: the length is V' − (section 0 length 4,096,000) − 2, as if section 1 started
at 4,096,002, but it starts at 4,096,032, so it ends at 4,096,032 + V' − 4,096,002 = V' + 30.
Nothing past V' is used. Sure.

Worked examples (750 GB → larger; V_old = 1,465,128,688):

| New disks | N | V' | section 1 nr_sects | l_size |
|---|---|---|---|---|
| 1 TB | 1,953,525,168 | 1,953,108,616 (fixed 1 TB class value 0x746A1288) | 1,949,012,614 | 1,953,108,614 |
| 2 TB | 3,907,029,168 | 3,907,008,688 (N − 20,480) | 3,902,912,686 | 3,907,008,686 |

### 3.2 `idedisk_capacity_2` and `preserv_disk_size_for_expand`

`preserv_disk_size_for_expand` is 1 only inside `X_RAID_EXPAND` (set before the create loop, reset
after; `X_RAID_CREATE` from user space forces it to 0). It is read only in `idedisk_capacity_2`
([dec] dj_raid_cmd.c:323, 659, 679; idedisk_capacity_2.c). Sure.

`idedisk_capacity_2(N)` (u = N − 4,096): default V = N − 20,480; fixed values for disks in a band of
16 M sectors above each nominal size (e.g. 750 GB → 1,465,128,688; 1 TB → 1,953,108,616). The
preserve flag only matters in two bands:

- **500 GB band**: if the old config's size `S_old` (from `dj_raid_cod_r`) satisfies
  N − 20,480 < S_old < u, keep **V = S_old** ("SPECIAL2! Use cfg_t") instead of shrinking.
- **1 TB band and above**: if S_old ≥ 0x746A1289 (> the 1 TB fixed value) and N − 20,480 ≥ S_old,
  use **N − 20,480** instead of the fixed 1 TB value ("SPECIAL2! Use dsk_t").

Meaning: a recomputed V never drops below the old configured size when the disk can hold it, so
`l_size` cannot exceed the new V. Note that S_old is the header size saved at the start of
EXPAND, i.e. **already V'** (set by the second replacement, §1.1), not V_old. For 750 GB → 1 TB or
2 TB the flag gives the same V as without it (1 TB: S_old = the fixed value, not above it; 2 TB:
outside both bands). It protects disks whose own computed V would fall just below the header size.
Sure (code), purpose likely.

All sizes are 32-bit: disks of 2 TiB (2^32 sectors) or more are not handled (`size_hi` = 0). Sure for
the driver; whether RAIDiator 4.1 refuses them explicitly: uncertain.

---

## 4. Partition table (Q3)

### 4.1 What Frontview computes

`$fv->{Volume}{disk}{hdX}{partition}` comes from `volumescan`, which saves `sfdisk -d /dev/hdX` for
each disk ([vs] `get_disk_info`), so the hash probably has **keys 1, 2, 3, 4, 5**, slot 4 empty (start 0,
size 0, Id 0) — layout A. Uncertain: the Perl parser inside `Frontview.pmc` was not read, and
`partition_new_disks` handles a sparse hash (layout B), see §4.2 and open point 1.

Stage 1 builds, for the base disk ([xp]:383-433):

- one line `start,size,id` per key in order;
- extended (`id == 5`): size := `Max_LUN_size − start` where `Max_LUN_size` = header size **read
  before the spool runs** (= V', set by the 2nd replacement) → **p3 ends exactly at V'** (the factory
  layout left 16,352 sectors free before V; the extended partition now has none);
- `p5` unchanged;
- new partition: start = `_align_sector(p5.start + p5.size + 1)` (round **up to a multiple of 8**,
  checked under QEMU [q]); size = `V' − start`, **capped** to the base's `freelist.largest_avail_size`
  (Frontview, not read); id = the last partition's id = `8e`.
- `new_partno` = number of keys + 1: **6** with the empty p4 key (layout A), **5** without (layout B)
  → `pvremove -f /dev/hdX<new_partno>`.

On the real NAS: p5 = [4,608,040, +1,460,504,296) → end 1,465,112,336; start of p6 =
align8(1,465,112,337) = **1,465,112,344**.

### 4.2 Resulting bytes (RAIDiator's sfdisk 2.12 under QEMU, on a file of V' sectors) [q]

Input (2 TB example, uncapped size):

```
32,4096000,83
4096032,512000,82
4608032,3902400656,5
0,0,0
4608040,1460504296,8e
1465112344,2441896344,8e
```

Result, **layout A** (sure given this input; whether Frontview produces this input is uncertain, see below):

| Where | Entry | Type | LBA start (relative) | Sectors |
|---|---|---|---|---|
| MBR (base sector 0) | p1 | 83 | 32 | 4,096,000 (unchanged) |
| MBR | p2 | 82 | 4,096,032 | 512,000 (unchanged) |
| MBR | p3 | 05 | 4,608,032 | **V' − 4,608,032** |
| MBR | p4 | 00 | 0 | 0 |
| EBR 1 @ 4,608,032 | p5 | 8e | 8 (→ 4,608,040) | 1,460,504,296 (unchanged) |
| EBR 1 | link | 05 | **1,460,504,304** (rel. to p3 start → 1,465,112,336) | **size of p6 + 8** |
| EBR 2 @ **1,465,112,336** (= old end of p5) | p6 | 8e | 8 (→ 1,465,112,344) | V' − 1,465,112,344 (or the cap) |

- Before: EBR 1 had no link entry (single logical partition). Sure [q].
- `p_table` = MBR bytes 0x1C0-0x1FF (from the 3rd byte of entry 1, plus `55 AA`). sfdisk writes
  sector 0 of the base disk; the driver traps that write and copies those 64 bytes into
  `dj_partition_table` and into the base entry's `+0x18` of the working superblock, of every present
  disk's copy, and into the base's `this_disk.p_table`, **in memory**; they reach the disk with the
  next superblock write (end of sync or reboot). Mirror entry stays zeros; its sector 0 stays zero.
  [dec] padre_do_rw_disk.c:103-125, sure.
- The EBRs live in section 1 and are mirrored to both disks at the same LBA. Sure.
- CHS fields: the run above used sfdisk's guessed geometry for a file (255 heads); the real
  geometry seen by RAIDiator's IDE driver may differ (16 heads would give end CHS `0f ff ff` instead
  of `fe ff ff`). They are not used by RAIDiator or Linux. For byte compatibility keep the existing
  CHS bytes of p1-p3 (p3's start does not move; its end CHS is already the "beyond 1023 cylinders"
  value) and use the same overflow triple for EBR 1's link and EBR 2. Uncertain (real MBR bytes not
  at hand).
- **Layout B** (if Frontview's hash is sparse: no p4 key, so 4 lines + the new one), same tool [q],
  sfdisk returns 0 and the result is **also usable**:

  | Where | Entry | Type | Start | Sectors |
  |---|---|---|---|---|
  | MBR | p1, p2 | 83, 82 | unchanged | unchanged |
  | MBR | p3 | 05 | 4,608,032 | V' − 4,608,032 |
  | MBR | **p4** | **8e** | **4,608,040** (the old PV, now a primary inside the extended) | 1,460,504,296 |
  | EBR 1 @ 4,608,032 | **p5** (new) | 8e | rel. 1,460,504,312 → **1,465,112,344** | V' − 1,465,112,344 |
  | — | no EBR 2 | | | |

  LVM finds the old PV by its label (now `hdX4`); stage 2's filter (type 8e not in VG `c`) picks the
  new `hdX5`; the `pvremove -f /dev/hdX5` of stage 1 hits the old PV through the not-yet-re-read
  kernel table and is refused by LVM without `-ff`. Evidence for A: `volumescan` stores
  `sfdisk -d`, which always lists four primaries. Evidence for B: `partition_new_disks`
  ([xp]:1141-1195) treats the hash as possibly sparse (`exists`, `,0,` fallback). **Uncertain**.

---

## 5. Stage 2 in execution order (boot 2): LVM and file system (Q4)

`expand_xraid` again from `rc3` (same preconditions, the sync must be over: otherwise "XRAID sync is
in progress. Stopped" and stage 2 waits for the next boot). `/.os_inplace_expansion` exists → second
branch ([xp]:462-848):

Perl part: `new_partitions` = every partition of type `8e` on every disk that is not a PV of VG `c`
(→ the new partition of the base, `hdX6` in layout A or `hdX5` in B; the mirror shows no table). `fs_blocks` = fs size in KiB;
`snapshot_extents` = `pe_total − pe_allocated` of VG `c` **before** extension (= the snapshot
reserve left free by Frontview).

Shell part (each step leaves a marker file for resumption):

1. LED/LCD; `/.os_expansion_partitions` written.
2. Resume only: if any of `/.os_expansion_{pvcreate,vgextend,lvextend,resize2fs}` exists,
   `X_RAID_EXPAND` again "just in case" and reload saved values.
3. **pvcreate** (if no later marker): `vgscan`; save `snapshot_extents`; `touch
   /.os_expansion_pvcreate`; zero the first KiB of each new partition; `pvcreate -v -ffy --force
   <new partition>` (on failure: zero it again, error).
4. If `/.os_expansion_vgextend` exists (resume): `vgreduce c <partitions>` first.
5. **vgextend**: `touch /.os_expansion_vgextend`, remove the pvcreate marker, `blockdev --rereadpt`
   on each partition, `vgextend -v c <new partition>`.
6. **lvextend**: `vgdisplay -c c` (field 13 pe_size KiB, 14 pe_total, 15 pe_alloc, 16 pe_free),
   `lvdisplay -c /dev/c/c` (field 8 LE count); **new_extents = pe_total − pe_alloc −
   snapshot_extents** (the snapshot reserve keeps the same number of extents; no cap: `max_le` = 0);
   save values; `touch /.os_expansion_lvextend`, remove vgextend marker; if snapshot LVs
   `/dev/c/c_*` exist, `lvchange -an /dev/c/c`; `lvextend -v /dev/c/c -l +new_extents`;
   `lvchange -ay /dev/c/c`. Which extents LVM 2.02.07 picks (p5's free tail first or the new PV) is LVM's
   allocator, not specified by RAIDiator.
7. **Online or offline**: `/c` is not mounted at this point of the boot → ONLINE = 1 if
   `tune2fs -l` shows `resize_inode` and no `/.os_expansion_resize2fs` marker.
8. Resume only (`/.os_expansion_resize2fs` present): `e2fsck -fy` if last check > 2 h, then
   `resize2fs -pf /dev/c/c <original size>`.
9. `touch /.os_expansion_resize2fs`, remove lvextend marker, then:
   - **online** (STARTUP and ONLINE): if fstab says ext2, switch it to ext3 and `JOURNAL=ordered`;
     write `/.os_online_expansion` (message strings) and **`exit`** — the rest of the spool (and
     `quit()`) is skipped. `rc3` mounts `/c`, then at its end starts `expand_online` in background:
     `resize2fs -pf /dev/c/c` on the mounted fs (kernel online resize), and on success removes
     `/.os_expansion_* /.os_addon_expansion /.os_inplace_expansion`.
   - **offline**: `e2fsck -C-1 -fy` if last check > 2 h; `resize2fs -pf /dev/c/c` (fills the LV);
     on success remove the resize2fs marker, mount `/c`, `df`, unmount, success mail, remove
     `/.os_inplace_expansion /.os_expansion_*`, `touch /.os_force_quotacheck`.

No reboot between pvcreate and resize2fs. The fs grows to the whole LV (no size argument except
on resume).

What `/tmp/Expand_XRAID` is: a generated `sh` script (header `. /frontview/bin/functions`,
`volume_expansion_failed`/`_succeeded` helpers, body, `rm -f $file`). `rc3` deletes any old copy at
boot ([rc3]:33), `expand_xraid` writes it, `rc3` runs it right after ([rc3]:229-230). Sure.

---

## 6. Failure handling and resumability (Q5)

| Case | What happens | Source, certainty |
|---|---|---|
| A create fails inside `X_RAID_EXPAND` | "Expand fail, will read back from COD.": re-reads the **current** superblock of every disk (the old config, written clean by the stop) and re-evaluates it; returns an error. **No restart of the array is visible on this path** (`do_dj_raid` stays 0 after the stop): mirroring would be off until the next boot, which starts from the old clean config without resync. | [dec] dj_raid_cmd.c:678-685, startstop_DJ_RAID.c. Code sure; "array left stopped" likely (a restart elsewhere not found) |
| `X_RAID_EXPAND` refused (not OPT) or no sync started | the script sets `error`, **but the `sfdisk` block still runs** and `/.os_inplace_expansion` is touched: p3/p6 then extend beyond section 1 (data there not mirrored) | [xp]:377-460 (no `error` guard). Sure (script); a RAIDiator hazard |
| Power loss between the stop and the start of EXPAND | disks hold the old config, clean: next boot redoes stage 1 | likely |
| Power loss after EXPAND wrote the new superblocks, before `/.os_inplace_expansion` | next boot: size − lsize = 2 → no EXPAND; then smallest r_size − lsize = 2 < 60 GiB → `die "Not all disks have free space"`: **stuck** (sections expanded, partitions maybe or maybe not, no LVM step) | [xp]:295, 326-329. Sure |
| Section 0 sync not over at boot 2 | stage 2 postponed to a later boot (marker stays) | [xp]:100-104, sure |
| Stage 2 interrupted | resumable via `/.os_expansion_{pvcreate,vgextend,lvextend,resize2fs}` plus saved values (`partitions`, `snapshot_extents`, `new_extents`, `pe_size`, `le_current`, `fs_blocks`); `vgreduce` before a re-`vgextend`; X_RAID_EXPAND replayed (idempotent: same sections, section 0 resynced, new ctime) | [xp]:504-536, 547-597, 748-765. Sure |
| Online resize fails | `expand_online` logs the error and leaves the markers; the next boot resumes in offline mode (resize back to the original size, then grow) | [eo]:13-22, [xp]:748-765. Sure |

---

## 7. Consequences for a Linux 6.18 reimplementation

1. **Preconditions** to enforce: both members online, counters 2/2/0/0, all sections `inited` 1,
   clean stop bit, no snapshot LV, VG `c` / LV `c` healthy, ext3/ext4 fs checked; V' (min of the
   members' computed V, **computed with RAIDiator's `idedisk_capacity_2` rules**) − `l_size` large
   enough to be worth it.
2. **Our replacement differs from RAIDiator's in two ways that matter here**:
   - `xraid-sb replace` sets only the entry's `+0x58`, not the header `0x20` = min of the present
     entries. After two replacements under 6.18 the header still says V_old, so RAIDiator will not
     start its own expansion (harmless, but it differs from `add_drive`).
   - It does **not** erase the new disk. RAIDiator declares section 1 in sync after EXPAND because
     larger disks were zeroed when added. After a 6.18 replacement, **[V_old + 30, V') may differ
     between the disks** (also seen by our `mirror_differs` sampling). The 6.18 expansion must make
     that range identical (zero it on both disks, or copy base → mirror over that range only, e.g.
     an md `repair` limited with `sync_min`/`sync_max`) **before** writing section 1 `inited` = 1;
     otherwise write `inited` = 0 and let RAIDiator copy all of section 1.
3. **Superblock** (both disks, the four copies, bis first, same content except `this_disk`): write
   the §3.1 "After" values directly in their final form (both members online, 2/2/0/0, both
   sections `inited` 1 if the mirror was verified, all `init_mark` 0, ctime = now, `l_size` =
   V' − 2, section 1 `nr_sects` = V' − 4,096,002, `+0x58` = each disk's V, `0x20` = V', base
   `p_table` = new MBR 0x1C0-0x1FF, `diskid` and other bytes kept). Mirroring RAIDiator exactly
   instead (mirror state 8, section 0 `inited` 0) is also accepted: RAIDiator then resyncs section 0
   at its next start. Mark the superblock "in use" (state bit 0 = 0) for the whole operation.
4. **Order** that stays recoverable: (a) superblock with the new sections, in use; (b) make the new
   range identical on both disks; (c) EBR 2 then EBR 1 link, then the base MBR (p3 size) — EBRs
   through the mirrored path (both disks, same LBA), MBR on the base only; (d) `pvcreate` on the new partition,
   `vgextend`, `lvextend` keeping the free-extent count (snapshot reserve); (e) `resize2fs`;
   (f) clean stop: state bit 0 = 1. Never leave the state "superblock expanded, no partition" on a
   disk RAIDiator might boot (it would `die` forever, §6) — or, if it happens, finish under 6.18.
5. **Partition layout**: a 6.18 reader must accept both A and B on a disk that RAIDiator itself
   expanded (B = a primary 8e partition inside the extended's range, the old PV moved from p5 to
   p4); a 6.18 writer may choose A (logical p6 behind p5, EBR 2 at the old end of p5).
6. LVM written by lvm2 2.03 must stay readable by RAIDiator's LVM 2.02.07 (text metadata format 2;
   no new flags/segment types; `pvcreate` with LVM2 label, 32 MiB extents). To check on the bench.

---

## 8. Open points

1. **Layout A or B** (§4.2): does Frontview's parse of `sfdisk -d` (`Volume_get_info`, in
   `Frontview.pmc`) keep an empty p4 key? Also `largest_avail_size`, which may cap the new partition
   (e.g. a final 8 MiB reserve as in "add volume"). Closable by calling `Volume_get_info` under QEMU
   with a fake `volumescan` output. Uncertain.
2. **Real CHS bytes** of the base MBR/EBRs (RAIDiator's IDE geometry), only for byte-exact output.
3. **channel_image (`+0x04`)** after EXPAND: recomputed by `get_channel_images` from
   `dj_raid_check_sb` at start; expected 3 (not checked on bytes). Likely.
4. **Erase of a larger replacement disk**: the size check jumps to the SECURITY ERASE path
   (zero-fill on failure) in the decompilation; not observed on a real disk. The whole "section 1 in
   sync after EXPAND" logic relies on it. Also add to the table in §1.1: Frontview's bytecode
   (`Frontview.pmc`, `get_handler.pmc`) holds no `expand_xraid`/`X_RAID_EXPAND` string: no
   "expand" button for X-RAID found (strings only; likely).
5. **Failure path of `X_RAID_EXPAND`** leaves the array stopped? (no restart found).
6. Whether `X_RAID_START` or `dj_raid_check_sb` ever recomputes header `0x20` from the entries
   (would make our replacement's header behave like RAIDiator's after a restart).
7. Disks ≥ 2 TiB: refused or silently truncated by RAIDiator 4.1 on the Duo.
8. Online `resize2fs` of the ext3 16 KiB-block fs: RAIDiator does it with its 2.6.17 kernel when
   `resize_inode` is present; under 6.18 prefer offline `resize2fs` (unmounted).
9. No test on the real NAS yet: a bench run (two larger disks, or images with a fake larger N) would
   confirm §2.3 and §3.1 byte for byte (`dmesg` "Expand ok, will write to COD.", the superblocks
   after boot 1 and boot 2).
