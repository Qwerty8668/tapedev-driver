# tapedev: Linux block driver for an emulated tape library

A Linux kernel module (`tapedev.ko`) for **Tapedev**, an imaginary tape library emulated as a PCI card in a modified QEMU. The driver exposes each section of the library as a block device, using the `blk-mq` layer and zero-copy DMA.

This project was written as Assignment 3 for the **Advanced Operating Systems (ZSO)** course at the Faculty of Mathematics, Informatics and Mechanics, University of Warsaw, in the 2025/2026 academic year.

## The device

The library consists of a PCI card with a proprietary interface and a tape library connected to it. Each Tapedev device has up to **8 independent sections**. A section holds a number of tapes of a single type (types 0 to 4), and together they form one continuous block device. At most one tape per section can be inserted at a time.

## Features

### Block devices

For every attached device (numbered from 0) the driver creates:

| File | Description |
|------|-------------|
| `/dev/tapedevX` | device `X` |
| `/dev/tapedevXsN` | section `N` of device `X`, a separate block device |

Supported operations are `REQ_OP_READ` and `REQ_OP_WRITE`. Biovec buffers are DMA-mapped, and the device reads and writes data directly in them. A single command handles at least 512 segments. A request that spans several tapes may be split into multiple device commands.

### ioctl

Each section file supports two calls (constants are defined in `tapedev.h`):

- `TAPEDEV_IOCTL_GET_INFO` copies section information to userspace: the number of tapes, the tape type and the currently inserted tape.
- `TAPEDEV_IOCTL_EJECT_TAPE` waits until the driver finishes the current read or write request, then ejects the tape if one is inserted.

### sysfs

Each section has three read-only attributes in `/sys/block/tapedevXsN/tape/`:

| Attribute | Meaning |
|-----------|---------|
| `tape_type` | tape type (0–4) |
| `tapes` | number of tapes in the section |
| `current_tape` | currently inserted tape, or `0` |

## Building

You need the kernel headers for the kernel version used in the ZSO labs.

```sh
make
```

This produces the `tapedev.ko` module, which you load with:

```sh
insmod tapedev.ko
```

## Running in QEMU

The driver needs a modified QEMU with the `tapedev` device, at commit `0855a81f6f1c6f5700e30cc9c5a46ce1b096fc10` or later. Older versions may execute read and write commands incorrectly with some page table configurations.

```sh
git clone https://gitlab.uw.edu.pl/zso/2026l-public/zad3-public.git
cd zad3-public
./configure --target-list=x86_64-softmmu --enable-virtfs --enable-gtk \
    --extra-cflags='-Wno-discarded-qualifiers -Wno-unused-but-set-variable'
cd build
make            # or ninja
```

Add the device when starting the VM. Repeat the option to emulate several devices:

```sh
-device '{"driver":"tapedev","data_dir":"data","tape_types":[0,1,2,3,4],"tapes":[50,40,30,20,10]}'
```

| Parameter | Description |
|-----------|-------------|
| `data_dir` | host directory where tape data is stored |
| `tape_types` | tape type (0–4) of each section |
| `tapes` | number of tapes in each section |
| `fast_mode` | `false` makes commands take longer, which helps when testing concurrency |

### Hot-plugging and removal

Start QEMU with `-qmp tcp:localhost:4444,server,wait=off`, then:

```sh
nc -v localhost 4444
{ "execute": "qmp_capabilities" }
{ "execute": "device_add", "arguments": { "driver": "tapedev", "data_dir": "data",
  "tape_types": [0,1,2,3,4], "tapes": [50,40,30,20,10] } }
```

In the guest:

```sh
echo 1 > /sys/bus/pci/rescan                              # detect the device
echo 1 > /sys/bus/pci/devices/0000:<device_id>/remove     # simulate removal
```

## Repository layout

| File | Contents |
|------|----------|
| `main.c` | the whole driver |
| `tapedev.h` | device constants: PCI IDs, register offsets, commands, status codes |
| `Makefile` | builds `tapedev.ko` from `main.c` |

## Design

### Code structure

`main.c` is split into sections:

- **register helpers:** small wrappers around `ioread32`/`iowrite32` for the global and per-section registers. Section `n` registers are at `BAR0 + (n + 1) * 0x100`.
- **device commands:** `tapedev_take_tape`, `tapedev_rewind`, `tapedev_fast_fwd`, `tapedev_read`, `tapedev_write` and `tapedev_eject`, all built on `tapedev_sect_cmd`, which writes the command register and waits for the result.
- **read and write:** `tapedev_queue_rq` prepares the request and `tapedev_handle_cmd` carries it out.
- **ioctl and sysfs**
- **probe and remove**

### Initialization (`probe`)

1. Allocate the private structure with `devm_kzalloc` and get a device number from an IDA.
2. Enable the PCI device and bus mastering, set a 41-bit DMA mask, map BAR0 and request a single (shared) IRQ vector.
3. Clear pending interrupts, enable the `INIT_DONE`, `HW_ERROR` and per-section done/error interrupts, enable the device and wait up to 5 s for `INIT_DONE`.
4. Register the block major number.
5. For each section, read the number of tapes, the tape type and the block size from its registers. Tape size is `(32 << type) * 8192` bytes and block size is `512 << reg`. Then create a tag set, a gendisk `tapedevXsN` and the `tape` sysfs group.
6. Create the `tapedevX` disk. Its capacity is the sum of all sections.

Errors at any step unwind everything set up before it.

### Request queue

Each section has its own `blk-mq` tag set with one hardware queue, `queue_depth = 1` and `BLK_MQ_F_BLOCKING`. A section therefore handles one request at a time, synchronously inside `queue_rq`, while different sections work independently and in parallel. Only `REQ_OP_READ` and `REQ_OP_WRITE` are accepted.

Queue limits: logical and physical block size equal to the section's block size, up to 512 segments per request, and 512-byte DMA alignment (`dma_alignment = 511`).

### Zero-copy DMA

`tapedev_queue_rq`:

1. maps the request into a 512-entry scatterlist stored in the request PDU (`blk_rq_map_sg`),
2. maps it for DMA (`dma_map_sg`),
3. allocates a 4 KiB coherent page table (512 × `u64`) for the device.

Each page table entry holds a DMA address shifted right by 9 in the upper 32 bits and a block count in the lower 32 bits. The device reads and writes the biovec pages directly, so data is never copied. The page table address is passed to the device through `BUFFER_PTR`, also shifted by 9, which is why a 41-bit DMA mask is enough.

### Requests spanning several tapes

All tapes in a section form one linear address space. `tapedev_handle_cmd` turns the request's starting sector into a tape number and an offset, then for every tape it touches:

1. `TAKE_TAPE`, `REWIND` and, if needed, `FAST_FWD` to the offset,
2. fills the page table from the scatterlist and issues `READ`/`WRITE`. One command covers at most 512 entries and `0x7FFF` blocks, and the loop repeats until the part of the request on this tape is done. A single scatterlist entry can be split across tapes or commands, and the position inside it is tracked by `sg_blk_off`.
3. `EJECT_TAPE`.

After the last tape the page table is freed and the scatterlist is unmapped.

### Interrupts and synchronization

- **Command completion:** every section has a `struct completion`. `tapedev_sect_cmd` reinitializes it, writes the command and waits with a 5 s timeout. The IRQ handler reads `IRQ_STATUS`, clears the bits it handles, records section errors in `sect_error` and calls `complete()` for each section that finished.
- **ioctl:** both ioctls are serialized by a per-section `ioctl_mutex`. `EJECT_TAPE` freezes the request queue with `blk_mq_freeze_queue`, which waits for the in-flight request to finish and blocks new ones. It then ejects the tape and unfreezes the queue.
- **Requests:** with `queue_depth = 1` the block layer never runs two requests on the same section at once, so request processing needs no additional locks.

### Removal (`remove`)

Resources are released in the reverse order of initialization:

1. delete the `tapedevX` disk,
2. for every section, remove the sysfs group, delete the gendisk and free the tag set (`del_gendisk` drains in-flight I/O),
3. unregister the block major,
4. disable the device, mask and clear all interrupts,
5. free the IRQ and vectors, clear bus mastering and free the device number.

Memory and the BAR mapping are released automatically through `devm`/`pcim`.

## Limitations

- `/dev/tapedevX` has the right capacity, but it does not handle I/O or ioctls. Data is accessed only through the section devices `tapedevXsN`.
- The tape is ejected after every request, so `current_tape` is usually `0` between requests.
- Every request starts with `REWIND` and `FAST_FWD`, which makes small random reads and writes slow, as on a real tape drive.
- One request per section is processed at a time.

## License

GPL-2.0 (`MODULE_LICENSE("GPL")`).

Author: Hubert Zientara
