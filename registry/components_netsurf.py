# Copyright The Phorepoc Authors
# SPDX-License-Identifier: GPL-2.0-only

r"""components_netsurf -- the netsurf-symbian layer's components (merged into core's registry when this repository is built:
PHOREPOC_ADAPTATIONS=<board adaptations>:<tls>:<webengine>:<netsurf-symbian>, see the pdk's tools/emitter/paths.py).

OS paths are relative to the merged OS tree. NetSurf is not in the tree: build.sh makes prebuilt archives under
$PHOREPOC_BUILD/thirdparty/{x86,arm}/netsurf/lib/ (NetSurf's core and libraries, curl, libpng, libjpeg, libwebp, Expat, FreeType, QuickJS-ng)
and the OpenSSL archives of the tls layer are .../thirdparty/{x86,arm}/lib/{libssl,libcrypto}.a, where the "thirdparty/..." paths
resolve; the components link them through x32_archives / arm_archives. The run-time resources (NetSurf's Messages and
style sheets, the Choices file, the CA bundle) are staged under .../netsurf/res/ and installed to \resource\phenetsurf\.

The engine ships only as a SIS (recipes/sis.sh); no key here is a ROM component."""
import os

from paths import OS_ROOT

BUILD = os.environ.get("PHOREPOC_BUILD", "/build")
# the patched NetSurf tree of an architecture (recipes/env.sh: $PHOREPOC_BUILD/netsurf-symbian-work/<arch>/netsurf-all)
_NS_LIBS = ("netsurf", "libwapcaplet", "libparserutils", "libhubbub", "libcss", "libdom", "libnsutils", "libnsbmp", "libnsgif",
            "libutf8proc", "libnsfb", "libnslog", "libnspsl", "libsvgtiny", "libexpat")
# link order: the browser core first, the libraries it uses behind it
_LIBS = ("netsurf", "libquickjs", "libcurl", "libssl", "libcrypto", "libpng", "libjpeg", "libwebp", "libfreetype", "libcss", "libdom",
         "libhubbub", "libparserutils", "libwapcaplet", "libnsutils", "libnsbmp", "libnsgif", "libutf8proc", "libnsfb",
         "libnslog", "libnspsl", "libsvgtiny", "libexpat")
_RES = ("Messages", "default.css", "internal.css", "quirks.css", "adblock.css", "welcome.html", "credits.html",
        "licence.html", "ca-bundle.crt", "Choices")
_DEFS = ["__SOFTFP=", "nsframebuffer", "small", "STMTEXPR=1", "WITH_CURL", "WITH_NSLOG", "WITH_UTF8PROC", "FB_USE_FREETYPE",
         "_POSIX_C_SOURCE=200809L", "_XOPEN_SOURCE=700", "_BSD_SOURCE", "_DEFAULT_SOURCE"]


def _tp(arch):
    """the thirdparty/ folder of an architecture (x32's is x86, as the tls repository's)"""
    return "x86" if arch == "x32" else arch


# The 64-bit builds (LP64: PHOREPOC_ARCH=arm64|x64) build the x32 entry with build_mmp_x32.py --arch: its paths and
# archives are that architecture's.
_LP64 = os.environ.get("PHOREPOC_ARCH") if os.environ.get("PHOREPOC_ARCH") in ("arm64", "x64") else None
_X = _LP64 or "x32"


def _flags(arch, var=""):
    """-I for NetSurf's own headers (the engine core is plain C against them) and the staged libnsfb ones; var = "-mbedtls":
    the build for older phones (recipes/env.sh, NS_TLS)."""
    src = f"{BUILD}/netsurf-symbian-work/{arch}{var}/netsurf-all"
    tp = _tp(arch)
    dirs = [f"{src}/netsurf", f"{src}/netsurf/include", f"{src}/netsurf/frontends", f"{BUILD}/thirdparty/{tp}/netsurf{var}/include/libnsfb"]
    dirs += [f"{src}/{lib}/include" for lib in _NS_LIBS[1:]]
    out = []
    for d in dirs:
        out += ["-I", d]
    return out


def _openssl_inc(arch):
    """OpenSSL 3's headers (tls repository): before Open C's, which has 0.9.8 under the same names (the seed source needs 3)"""
    return f"{BUILD}/thirdparty/include/openssl3" + (f"-{arch}" if arch in ("arm64", "x64") else "")


def _archives(arch, var=""):
    tp = _tp(arch)
    libs = [a for a in _LIBS if a != "libcrypto"] if var else _LIBS
    tls = {"libssl": "libmbedtls"} if var else {"libssl": "libssl", "libcrypto": "libcrypto"}
    return [f"thirdparty/{tp}/lib/{tls[a]}.a" if a in tls else f"thirdparty/{tp}/netsurf{var}/lib/{a}.a" for a in libs]


def _res(arch, var=""):
    tp = _tp(arch)
    return [rf"resource\phenetsurf\{f}=thirdparty/{tp}/netsurf{var}/res/{f}" for f in _RES]


COMPONENTS = {
    # The NetSurf engine as a Phorepoc web-engine package: an ECom plug-in (interface 0xE7016B01, webengine repository). The
    # browser frontend discovers and loads it (WebKit's implementation 0xE7016B10 first, then this 0xE7016B11).
    "phewebengine_netsurf": dict(mmp=os.path.join(OS_ROOT, "src/phewebengine_netsurf/group/phewebengine_netsurf.mmp"),
                                 allow_wsd=True, static_ctors=True, cdriver=True, rtti=False,
                                 incs_first=[_openssl_inc(_X)], defs=_DEFS + ["PHE_NS_QJS"],
                                 flags=_flags(_X), rom_data=_res(_X),
                                 x32_archives=_archives("x32"), arm64_archives=_archives("arm64"), x64_archives=_archives("x64"),
                                 # 64-bit (an ELF -shared link, lp64link.py): the archives' names stay unexported and unused code
                                 # is dropped, as the x32 and ARM links do (libwebp's encoder-side WebPGetColorPalette was kept
                                 # and its palette.c callee became a link stub)
                                 ldflags=["-Wl,--exclude-libs,ALL", "-Wl,--gc-sections"]),
    # The same plug-in on ARM (ARMv6 and up).
    "phewebengine_netsurf_arm": dict(mmp=os.path.join(OS_ROOT, "src/phewebengine_netsurf/group/phewebengine_netsurf.mmp"),
                                     rom="phewebengine_netsurf.dll", device=True,
                                     allow_wsd=True, static_ctors=True, cdriver=True, rtti=False,
                                     incs_first=[_openssl_inc("arm")], arm_incs_first=True,
                                     defs=_DEFS + ["PHE_NS_QJS"], flags=_flags("arm"),
                                     rom_data=_res("arm"), arm_archives=_archives("arm")),
    # For older Symbian phones: curl over mbedTLS, a package of its own (netsurf-symbian-legacy-arm.sis), never in an image.
    "phewebengine_netsurf_legacy": dict(mmp=os.path.join(OS_ROOT, "src/phewebengine_netsurf/group/phewebengine_netsurf_legacy.mmp"),
                                        device=True, package_only=True, arm_only=True,
                                        allow_wsd=True, static_ctors=True, cdriver=True, rtti=False,
                                        defs=_DEFS + ["PHE_NS_QJS", "PHE_NS_MBEDTLS", "MBEDTLS_PLATFORM_MS_TIME_ALT"],
                                        flags=_flags("arm", "-mbedtls"), rom_data=_res("arm", "-mbedtls"),
                                        arm_archives=_archives("arm", "-mbedtls")),
}

# The engine plug-in ships only as a SIS, so it is LOADED FROM RAM, where the loader validates each image (the export
# directory inside the code part; x32: the RIP-relative data references as relocations). `sis` lays it out that way.
for _k in COMPONENTS:
    COMPONENTS[_k].setdefault("sis", True)
