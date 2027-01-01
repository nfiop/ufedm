# ufedm - Userspace flash ECC & data management v2

`ufedm` is a kernel module which registers new `mtd` devices on top of 
"raw" mtd devices, so these devices act as a proxy for I/O requests.

It also registers a new character device which userspace should open
for handling of I/O requests - especially for managmenent of error-correction
and things alike.

In version 2, we no longer spawn any proxy MTDs or proxy device nodes
automatically - instead, the user asks the kernel module to attach to
backing MTDs.

Also, in version 2, we support virtual proxy MTDs, which are merely a
type of proxy MTD that doesn't rely on a backing MTD to function, so it
can use a userspace backing storage instead.

## Prepare for compiling

If not clean, clean the build directory
```sh
./build.sh clean
```

## Cross compile (with buildroot)

Simply run (with adjustments to your buildroot path):
```sh
./build.sh --buildroot ../buildroot/
```

## How do I use this repository?

See instructions about [testing](TESTING.md) to learn more about actual
usage.

### Data restoration as an example use case

Data restoration people might find using `nandsim` extremely valuable -
it could be useful in case of a damaged chip and having a backup, even
one that's incomplete, from a chip, without needing the actual physical
chip or risking ruining the actual data on the chip further.

In such case you can identify bad block markers yourself and instantiate
an appropriate `nandsim` instance with the data to examine valuable data
and keeping a backup of such data before trying to apply it on a new
chip.

## Supported Linux versions

This component is currently supported on kernel versions 7.x - for now -
7.0, 7.1 and 7.2.

Future kernel versions might be supported, if necessary.

It is also supported on version 6.18.8 of the Linux kernel, so presumably
it could be compiled on the 6.18.x series, and possibly even on the entire
6.x series - although I didn't verify this.

While it might be possible to add support for earlier kernel versions like
the 5.x and even the 4.x series, I'm not very interested in supporting such
setups, so unless there's an obvious reason to add support, I rather keep
the code simpler (less `#ifdef`s for selecting code paths for specific
kernel versions).
