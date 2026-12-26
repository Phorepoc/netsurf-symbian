# netsurf-symbian

This is [NetSurf](https://www.netsurf-browser.org) running on Phorepoc OS, as a web engine for the Phorepoc browser. It's a
small, fast engine with HTML, CSS, images, https (TLS 1.3 through OpenSSL) and JavaScript (QuickJS-ng), and it fits devices with
little memory. The browser app finds it through the web-engine plug-in interface once it's installed.

The engine is never part of an OS image. It ships as a SIS file, `netsurf-symbian-x32.sis` for PC images and
`netsurf-symbian-arm.sis` for ARM devices, and you install it from the Catalogue store. The SIS carries the licence texts,
`NOTICE` and the written source offer.

This repository does not keep a copy of NetSurf. The recipes download the tree named in `sources.lock` and the libraries it needs, check
each one against its SHA-256, and build them for Phorepoc OS. This repository holds the port itself, the patches and the
recipes.

## Building

NetSurf needs the [tls](https://github.com/Phorepoc/tls) repository for OpenSSL, mbedTLS and the certificates the engine trusts, and
the [webengine](https://github.com/Phorepoc/webengine) repository for the plug-in interface. Check out core, the
[pdk](https://github.com/Phorepoc/pdk), tls, webengine and this repository side by side, and run `phe source export -a` once.
Then build the libraries in the toolchain's base image:

```sh
docker run --rm -v "$PWD/..:/src" -e PHOREPOC_PDK=/src/pdk -e PHOREPOC_CORE=/src/core -e PHOREPOC_BUILD=/src/core/build \
    -e PHOREPOC_ADAPTATIONS=/src/tls:/src/webengine:/src/netsurf-symbian \
    -e PHOREPOC_ADAPTATION_NAMES=tls:webengine:netsurf-symbian \
    ghcr.io/phorepoc/base bash /src/netsurf-symbian/recipes/prebuild.sh
```

Add `-e PHOREPOC_ARCH=arm` for an ARM device. Once that's done, build the component:

```sh
export PHOREPOC_ADAPTATIONS=<device repositories>:<tls>:<webengine>:<netsurf-symbian>
phe component build -b myboard phewebengine_netsurf
```

For an ARM board, that's `phe component build -b myboard -arch arm phewebengine_netsurf_arm`. The pdk's `package.yml` does
all of this on every release (`.github/workflows/release.yml`), and `recipes/sis.sh` makes the SIS.

## Two packages for ARM

| package | for | TLS library |
|---|---|---|
| `netsurf-symbian-arm.sis` | Phorepoc OS on 32-bit ARM phones | OpenSSL 3.5 |
| `netsurf-symbian-legacy-arm.sis` | older Symbian phones (Symbian^3 and its updates) | mbedTLS 3.6 |

Older phones have little memory, and OpenSSL makes the engine almost a megabyte larger, so their package keeps mbedTLS. `recipes/prebuild.sh` builds both on ARM (`NS_TLS=mbedtls` in `recipes/env.sh` is the second one), and the component is `phewebengine_netsurf_legacy`. Both have the same package UID, so installing one replaces the other. The engine for older phones checks certificates against the list in its package and does not hand the certificates of a page to the browser.

## What's in here

- `os/src/phewebengine_netsurf/` is the plug-in: `phewebengine_netsurf.cpp` is the ECom adapter, and `phengine_ns.c` drives
  NetSurf on its own thread and draws pages into a bitmap the browser shows.
- `os/src/netsurf/` has the header that closes a few Open C gaps in every NetSurf file.
- `patches/` are Phorepoc's changes to the NetSurf tree: platform guards for Symbian's libc, the resource path of the engine, a
  stack size for QuickJS and a fix for `document.title`.
- `os/data/netsurf/` has the `Choices` files, which name the fonts of the Phorepoc images and the CA bundle.
- `recipes/` downloads and builds NetSurf and the libraries it needs: curl, libpng, libjpeg, libwebp, Expat, FreeType and QuickJS-ng.
- `registry/` has the component entries the pdk builds.

The engine trusts the authorities of the system it runs on, with the changes the user made in the Control Panel (`trust_symbian.cpp` of the tls repository). The CA bundle in the package is for systems without a list of their own.

## License

This repository is under NetSurf's licence (GPL-2.0-only), as port work on NetSurf; the engine links into one DLL. The other libraries keep their own licenses, which `NOTICE` lists.
Files adapted from other projects keep their authors' copyright (see `AUTHORS` and `NOTICE`). Contributions are under the same terms. Add your name to `AUTHORS` in your first pull request.
