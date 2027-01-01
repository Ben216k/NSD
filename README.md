# NSD

NSD is a file format intended for the decrypted game contents of a Nintendo Switch or Nintendo Switch 2 game. It is inspired by NSP/NSZ files and designed to mirror those while staying decrypted. They are designed to hold ALL files from a game content archive like control, meta, legal, and html, not just ExeFS and RomFS. They hold the base game and a delta update, and files for a second program of a game, such as a Switch 2 Edition. This should be optimized for playing from and as a complete, no-data-missing archive format.

It does not stand for anything in particular, it is NSP with the P replaced with a D for decrypted.

The full spec is outlined in [SPEC.md](SPEC.md).

> [!Note]
>
> This is work in progress! I'm open to changing or polishing things, especially if we can get the community to ditch NUP and build better tools around a better ROM format. Version 1 should be really good, and will stay supported.
> 
> If you make any program that takes NUPs, please consider adding support for NSDs. Reach out if you do! (Ben216k on GitHub, GalexyEndX on r/Switch2Hacks Discord)
> 
> My goal is to remove the need to even mention NUP in this repository. :p

## Why not NUP?

| | **NUP** | **NSD** |
|---|---|---|
| **Compression** | Each file is one zstd frame (difficult to play games off of without decompressing the whole thing) | 256 KiB blocks, so any offset can be read directly |
| **Updates** | Stores changed files whole | Only changed data as delta over base |
| **RomFS** | Rebuilt from loose files | Original image byte for byte |
| **Games with multiple programs** | One base package, no special support | Supported |
| **DLC updates** | Reserved | Supported |
| **Manual, legal, content records** | No defined place | Included |

Basically: NSD contains everything, is faster and easier to play from, and is more accurate to the original content archives. If you have old NUP dumps, you likely don't have all the files from the game, like `control`, which contains things like the version number or save data size, or the entire Switch 2 Edition of your game. You may also be storing basically the whole game twice, since the update is stored as a whole game instead of just the changes in some old NUP dumps. I would recommend re-dumping your games with `nsd-dump`, and DO NOT try to convert NUPs and make incomplete NSDs. 

## Included Tools

### `nsd-dump`

Basic game dump tool homebrew app. Launch nsd-dump over the game you intend to dump. It does some validation, calculates the deltas, and writes the resulting full `.nsd` game dump to the SD card in `sdmc:/switch/nsd-dump/`. If you press X instead of A, you can dump to an exFAT external drive. It must be run with any game mods off, it should catch that ahead of time (kaiHEN attach module and plugins are automatically excluded). 

It should be relatively quick. Donkey Kong Bananza (9.5 GB) took 3 minutes and Mario Kart World (23.4 GB) took about 7 minutes. Both of those were from their digital installs. I don't have a Switch 2 cartridge to test, but I do know Switch 1 cartridges are a fair amount slower than they would be digitally.  It will also be slower if you have a non-express card, please buy an express card.

The number it advertises for potential storage space is usually about double than what it will end up taking. In the special case of Hollow Knight: Silksong, it was 4.23x what was dumped. This is because it can't check delta or compression savings until it starts dumping.

The only real limitation is that it can't dump cartridge Switch 1 updates while the Switch 2 update is installed. Splatoon 3 (digital, Switch 2) also can't dump its base game, because it doesn't exist on the console. 

Some games may require kaiHEN's LayeredFS to be enabled to be dumped, those games will require extra storage on the SD card while dumping. This is for special games with multiple programs whose updates are inaccessible from their other programs, which nsd-dump needs to partial dump before restarting into other programs in the game to finish the dump process.

**To build:** `make -C dumper` (requires devkitPro, ounce-devkit, and a 32-bit ARM compiler like devkitARM or any `arm-none-eabi-gcc`)

### `nsdtool`

```
usage: nsdtool <command> ...

  info <file.nsd>                 List the base, updates and add-ons, and what each one holds
  files <file.nsd> [content ID]   List every file in it, or in one content, with SHA-256 and size
  verify <file.nsd>               Check that nothing in it is damaged
  hash <file.nsd> [-v]            Print its dump hashes, which match for everyone with the same version
  compare <file.nsd> <file.nsd>   Show where two dumps of a game differ
  extract <file.nsd> <folder>     Unpack it into a new folder
  pack <folder> <file.nsd>        Make an NSD from an unpacked folder

Options for hash:
  -v           Also print the text each hash is made from

Options for pack:
  -w           Store updates whole, not as patches over what they update
  -l <level>   zstd level, 1 to 22 (default 3)
  -b <n>       Compress in blocks of 2^n bytes, 14 to 20 (default 18, which is 256 KiB)
  -t <count>   Threads to use (default: one per core)

Without -w, -l and -b, packing the same contents always gives the same file, byte for byte.
SPEC.md describes how an unpacked folder is laid out.
```

**To build:**
- macOS: `make`
- Linux: `make` (requires OpenSSL's headers)
- Windows: `make CC=gcc` in MSYS2's UCRT64 shell

I have `scripts/nsp_to_nsd.py` that converts Switch 1 NSPs and XCIs (needs keys). It also currently needs macOS and Python 3.11+.

**I have only used this on Mac, but it does compile and pass tests for Windows and Linux.** Let me know if it works well on other platforms.

### `lib/nsd.h`

Library for tools that need to read and write NSD files to ease adding support. For reading it especially helps since it can give you each section as if it were never compressed or patched. 

#### Reading

- You provide a callback that reads bytes at an offset so that the file can be anywhere (disk, SD card, or network)
- `nsdOpen` opens the whole game, checks that it's complete, and connects each update to the base
- Every section then reads like a normal, uncompressed file, from any offset. Decompression and update patches happen underneath, so an updated RomFS looks like one full image.
- Reads don't allocate memory. Each open file is for one thread at a time.
- It lists the base, updates, and DLC with their IDs and versions, and can find a file by path inside a RomFS

#### Writing

- You give it the sections, and it does compression, hashes, and layouts, using multiple threads.
- `nsdMatch` finds what an update shares with its base to make deltas.
- It produces the same bytes on every system, so any dump of the same game is comparable.

## License

NSD is licensed under the MIT License ([LICENSE](LICENSE)), with the exemption below.

Exemptions:
- [Nintendo](https://github.com/Nintendo) is exempt from MIT licensing and may (at its option) instead license any source code authored for NSD under the Zero-Clause BSD license.

Third Party Licenses: [zstd](third_party/zstd/LICENSE), [FatFs](third_party/fatfs/LICENSE), [ounce-hbloader](third_party/ounce-hbloader/LICENSE.md).

This repository does not endorse or tolerate piracy of any kind. Sharing or distributing copyrighted software content, like NSD files are designed to hold, is illegal. NSD is intended solely for personal game archives.

## Credits

- hactool for helping decode Switch 1 games
- Atmosphère for everything they do
- kaiHEN for the Switch 2 Homebrew environment
- NSZ for its file format NSD is based on.
- Nintendo for the Nintendo Content Archive format and the Nintendo Submission Package format that this format is also based on.