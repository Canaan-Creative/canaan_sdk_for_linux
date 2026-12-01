# SPDX-License-Identifier: MIT
# Copyright (c) 2026, Pavlenex
#
# For the licensing terms, see the LICENSE file (MIT License).
#
# NO WARRANTY. The Software is provided "AS IS", without warranty of any kind, express or
# implied, including but not limited to the warranties of merchantability, fitness for a
# particular purpose and non-infringement. In no event shall the authors or copyright
# holders be liable for any claim, damages or other liability arising from, out of or in
# connection with the Software or the use or other dealings in the Software.

SUMMARY = "C API over the Stratum V2 Reference Implementation crates"
DESCRIPTION = "Builds libsv2_ffi.a and sv2_ffi.h from stratum-mining/sv2-ffi for riscv64."
HOMEPAGE = "https://github.com/stratum-mining/sv2-ffi"

LICENSE = "MIT | Apache-2.0"
LIC_FILES_CHKSUM = " \
    file://LICENSE-MIT;md5=abd40148cf3f5fc7a8052c45980fa081 \
    file://LICENSE-APACHE;md5=86d3f3a95c324c9479bd8986968f4327 \
"

SRCREV = "3ac5f2af025395b0d3d6af621e34121d9e009f2c"
SRC_URI = "git://github.com/stratum-mining/sv2-ffi.git;protocol=https;branch=main"
S = "${WORKDIR}/git"
B = "${WORKDIR}/build"

RUST_TARGET = "riscv64gc-unknown-linux-gnu"
CARGO_HOME = "${DL_DIR}/cargo-home"

do_configure[network] = "1"
do_configure() {
    export CARGO_HOME="${CARGO_HOME}"
    mkdir -p "${CARGO_HOME}"
    cargo fetch --locked --manifest-path "${S}/Cargo.toml"
}

do_compile() {
    export CARGO_HOME="${CARGO_HOME}"
    export CARGO_TARGET_DIR="${B}/target"

    cc_bin=$(printf '%s' "${CC}" | awk '{print $1}')
    cc_args=$(printf '%s' "${CC}" | cut -s -d' ' -f2-)
    export CC_riscv64gc_unknown_linux_gnu="${cc_bin}"
    export CFLAGS_riscv64gc_unknown_linux_gnu="${cc_args} ${CFLAGS}"
    export AR_riscv64gc_unknown_linux_gnu="${AR}"
    export CARGO_TARGET_RISCV64GC_UNKNOWN_LINUX_GNU_LINKER="${cc_bin}"

    host_cc=$(printf '%s' "${BUILD_CC}" | awk '{print $1}')
    export CC_x86_64_unknown_linux_gnu="${host_cc}"
    export AR_x86_64_unknown_linux_gnu="${BUILD_AR}"
    export CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_LINKER="${host_cc}"

    cargo rustc --offline --color never --manifest-path "${S}/Cargo.toml" \
        --locked --release --lib --crate-type staticlib \
        --target "${RUST_TARGET}" --target-dir "${CARGO_TARGET_DIR}" \
        -- --print native-static-libs 2>"${B}/rustc.log" || {
            cat "${B}/rustc.log" >&2
            exit 1
        }
    sed -n 's/.*native-static-libs: //p' "${B}/rustc.log" | tail -n 1 > "${B}/native-static-libs.txt"
}

do_install() {
    install -d "${D}${libdir}/pkgconfig" "${D}${includedir}"
    install -m 0644 "${B}/target/${RUST_TARGET}/release/libsv2_ffi.a" "${D}${libdir}/libsv2_ffi.a"
    install -m 0644 "${S}/include/sv2_ffi.h" "${D}${includedir}/sv2_ffi.h"

    native_libs=$(tr ' ' '\n' < "${B}/native-static-libs.txt" | awk 'NF && !seen[$0]++' | tr '\n' ' ' | sed 's/ $//')
    [ -n "${native_libs}" ] || native_libs="-lgcc_s -lutil -lrt -lpthread -lm -ldl -lc"

    cat > "${D}${libdir}/pkgconfig/sv2_ffi.pc" <<EOF
prefix=${prefix}
libdir=${libdir}
includedir=${includedir}

Name: sv2_ffi
Description: C API over the Stratum V2 Reference Implementation crates
Version: ${PV}
Libs: -L\${libdir} -lsv2_ffi ${native_libs}
Cflags: -I\${includedir}
EOF
}

ALLOW_EMPTY:${PN} = "1"
FILES:${PN}-dev += "${includedir}/sv2_ffi.h ${libdir}/pkgconfig/sv2_ffi.pc"
FILES:${PN}-staticdev += "${libdir}/libsv2_ffi.a"
