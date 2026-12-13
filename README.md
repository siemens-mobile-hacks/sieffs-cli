# sieffs-cli

Read and edit Siemens phone fullflash images on Linux. The executable is called
`sieffs`. Download the binary for your architecture, make it executable with
`chmod +x sieffs`, and place it on your PATH. It includes Node.js, the native
sieffs driver and node-sie-ffs. No runtime installation is required.

## First steps

```sh
sieffs EL71.bin                         # Show drives, capacity and free space
sieffs EL71.bin ls -lah 0:/Pictures
sieffs EL71.bin tree -L 2
sieffs EL71.bin tree -afi --noreport | grep -i '\.jpg$'
sieffs EL71.bin stat 0:/Pictures/MMS/Dice.jpg
sieffs EL71.bin cat 0:/Pictures/MMS/Dice.jpg | sha256sum
sieffs EL71.bin pull 0:/Pictures/MMS/Dice.jpg
sieffs EL71.bin push replacement.jpg 0:/Pictures/MMS/Dice.jpg -o edited.bin
sieffs edited.bin rm 0:/Pictures/MMS/Dice.jpg --in-place
```

Run `sieffs --help` or `sieffs IMAGE COMMAND --help` for usage. Omit the command
for `info`. Add `-v` for the backend and geometry. `--json` exposes structured
listings, metadata and operation reports. `cat` always returns raw bytes.
Use `--color auto|always|never`, `--no-progress` or `-q` to control terminal output.

## Paths and listings

The virtual root `/` contains the drives. Use the drive names shown by
`sieffs IMAGE`. For example, on an EL71 all these paths name the same directory.

```text
0:/Pictures
'0:\Pictures'
/Data/Pictures
Data:/Pictures
FFS_0/Pictures
/FFS_0/Pictures
```

Quote paths with spaces and backslashes. Numeric and letter drive prefixes
are absolute. Relative paths start at the virtual root, or the current directory
in the shell. Filename lookup follows the phone's case folding rules.

`ls` uses columns on a terminal and one name per line in a pipeline. Long
listings show Siemens attributes in **drhsap** order (directory, read-only,
hidden, system, archive, protected), size, date and name. Use `-a` to show
hidden entries, `-R` to recurse, `-S` or `-t` to sort and `-r` to reverse.
`tree -fi --noreport` prints a flat path list. Add `-a` for hidden entries.

## Transfers and edits

```sh
sieffs phone.bin pull                    # All drives under ./phone/
sieffs phone.bin pull / ./dump           # ./dump/Data, ./dump/Cache, ...
sieffs phone.bin pull 0:/Pictures        # ./Pictures and everything inside
sieffs phone.bin push ./Pictures 0:/ -o new.bin
printf 'hello\n' | sieffs phone.bin push - 0:/note.txt -o new2.bin
sieffs phone.bin mkdir -p 0:/Notes/Work --in-place
sieffs phone.bin cp -r 0:/Pictures 1:/ --dry-run
sieffs phone.bin mv 0:/a.txt 0:/b.txt --in-place
sieffs phone.bin rm -r 0:/Notes --dry-run
sieffs phone.bin rmdir 0:/Empty --in-place
```

- `pull` and `push` always recurse. An existing destination directory receives
  the source basename. A new destination supplies the exact new name. Pulling
  the virtual root puts its drives directly in the specified directory.
- `pull` preserves timestamps and refuses local file collisions unless given
  `--overwrite`. Use `--skip-errors` for partial recovery. A skipped entry
  gives a nonzero exit status. Completed local files remain after an error.
- `push` merges directories and replaces existing files. Add `--no-clobber`
  to abort on collisions. Local symlinks are excluded from uploads with an error.
- `cp` works across drives. `mv` stays on one drive and refuses occupied names.
  `rm -r` is required for directory trees. Drive roots are protected.
- Every edit needs `-o FILE`, `--in-place` or `--dry-run`. Existing output
  images need `--overwrite-output`. Use a new output file to retain a backup.
  Edits are staged in memory, reopened for verification and saved via a
  temporary file in the destination directory. Allow space for a full copy.
  In-place replacement changes the file inode. Other hard links retain the old image.

## Interactive editing

```text
$ sieffs phone.bin shell
sieffs:/> cd 0:/Pictures
sieffs:0:/Pictures> ls
sieffs:0:/Pictures> push ./photo.jpg .
sieffs:0:/Pictures*> changes
sieffs:0:/Pictures*> save edited.bin
sieffs:0:/Pictures> exit
```

Use Tab completion, arrow keys, `cd`, `pwd`, `lcd`, `lpwd`, `lls` and `help`.
The star marks pending changes. A failed operation keeps earlier changes.
`discard` returns to the last save. `save FILE` switches to the new image,
and `save --in-place` replaces the current image. Use `--yes` for shell formatting.
For shell integration run `sieffs completion bash`, `sieffs completion zsh`
or `sieffs completion fish` and load the output in the corresponding shell.

## Filesystems

| Family | Automatic backend | Access |
| --- | --- | --- |
| SGOLD2, SGOLD2 ELKA | native sieffs | Read and write |
| SGOLD | node-sie-ffs | Read and write, prototypes read-only |
| EGOLD with Card-Explorer | node-sie-ffs | Experimental writes, version 1 read-only |
| Other supported EGOLD and FAT | node-sie-ffs | Read-only |

Use `--backend auto|native|node`. Automatic detection uses node-sie-ffs
partition tables and maps split drives such as the S75 Data drive. The native
driver handles supported layouts. The JS reader handles other layouts and can
recover names containing a NUL. Those names use the visible symbol ␀ on Linux
and are read-only. Keep an original dump, especially for experimental EGOLD writes.

```sh
sieffs phone.bin diagnose
sieffs phone.bin cleanup 0:/ --dry-run
sieffs phone.bin format 1:/ -o empty-cache.bin --yes
```

The node-sie-ffs maintenance API diagnoses interrupted writes on SGOLD2 and
ELKA, cleans stale directory entries on writable volumes, and formats a single
SGOLD2 or ELKA partition. **Formatting erases every entry on the drive.**
Inspection uses read-only mounts. A writable mount can perform normal
firmware-style recovery on the edited copy.

## Build and test

Use Linux, Node.js 22 with headers, npm, GCC/G++ with C++20 support, Python 3,
Ninja, curl and xz. The release build downloads the pinned Node source and
compiles it once. Set JOBS to control parallelism (default 4).

```sh
npm ci
npm test
node build/sieffs.cjs phone.bin info
JOBS=4 npm run release
dist/sieffs --version
SIEFFS_BIN=dist/sieffs node --test tests/*.test.cjs
```

CI builds on native x86-64 and ARM64 Linux runners. The development CLI loads
a local Node-API addon. The release links it directly and embeds the bundled
JavaScript. Use `--licenses` for third-party notices. See [vendor/README.md](vendor/README.md)
for the library snapshots. Tests synthesize their own images. No firmware is
distributed with this project.

For an optional read and write comparison against local dumps, run
`npm run test:images -- /path/to/EL71.bin /path/to/S75.bin` after building.
The test only edits copies in memory. It checks file contents, reopens edited
images, and compares bytes outside the edited partition.

## Recovery notes

An image can contain a partition table without usable root directories.
The CLI keeps readable drives, reports the missing roots, and refuses an
image with none. If the partition map extends beyond the file, the CLI
allows recovery reads only. Use `--backend node` to inspect an alternate
interpretation of an SGOLD2 or ELKA filesystem.

The native driver reads a file up to the size in its header. It fills
missing bytes with zeros. The JS reader uses the data records' combined
length and omits broken chains. On modern images, `diagnose` in automatic
mode checks for size disagreements and entries only one reader can see.
It does not repair files or establish which data is original.
