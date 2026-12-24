# cscan

High-performance Linux disk usage scanner that outputs the `disk`-compatible `scan.txt` format.

## Features

- Raw Linux `getdents64` directory reads
- Raw Linux `statx` metadata queries
- Bulk directory traversal with `openat2(RESOLVE_NO_XDEV)` mount-boundary protection
- Actual allocated disk size from `stx_blocks * 512`
- Thread pool for parallel directory scanning
- Compatible `[FILE]:path,size` and `[FILE_DIR]:path,size` records
- Symlinks are not followed

## Build

```bash
make
```

## Usage

```bash
./cscan [OPTIONS] [ROOT]

./cscan -j 16 -t 1GB -o scan.txt /home
./cscan --root /data --threshold 100MB --cross-device --exclude /data/cache
```

The default root is the current directory, the default threshold is `1GB`, and the default output is `scan.txt`.

`-j` sets the worker count. `-x` allows traversal across filesystem mounts. `-a` disables the default `/proc`, `/sys`, and `/dev` exclusions. `--exclude` excludes an exact path or subtree and may be repeated.

Supported threshold suffixes: `B`, `KB`, `MB`, `GB`, and `TB`.

## Output

```text
[FILE_DIR]:/data/videos,8.50GB
[FILE]:/data/videos/movie.mkv,8.50GB
```

By default, entries are written to both `scan.txt` and stdout. Use `--quiet` to disable stdout.
