#!/usr/bin/env bash

# Runtime libraries and command-line tools shared by the bootstrapped stack.
# Called in the install executor's per-package working directory.
fetch_system_source() {
    local package=$1 version=$2 url=$3 archive
    archive="${KEZ_WORKDIR}/.cache/bootstrap/${url##*/}"
    mkdir -p "${archive%/*}" source
    if [[ ! -s ${archive} ]]; then
        curl --fail --location --retry 2 "${url}" -o "${archive}.part"
        mv "${archive}.part" "${archive}"
    fi
    tar -xf "${archive}" --strip-components=1 -C source
    cd source
}

system_configure_install() {
    ./configure --prefix="${KEZ_SYSTEM}" --libdir="${KEZ_SYSTEM}/lib" \
        --disable-static "$@"
    make -j"${KEZ_NPROC}"
    make install
}

build_system_extra() {
    local package=$1 version folder source_url extension=tar.xz
    if is_installed "${package}"; then return 0; fi
    version=$(yq -r ".system-stack.\"${package}\"" "${KEZ_HOME}/manifest.yaml")
    case ${package} in
        bzip2) source_url="https://sourceware.org/pub/bzip2/bzip2-${version}.tar.gz" ;;
        libffi) source_url="https://github.com/libffi/libffi/releases/download/v${version}/libffi-${version}.tar.gz" ;;
        libxcrypt) source_url="https://github.com/besser82/libxcrypt/releases/download/v${version}/libxcrypt-${version}.tar.xz" ;;
        expat) source_url="https://github.com/libexpat/libexpat/releases/download/R_${version//./_}/expat-${version}.tar.xz" ;;
        openssl) source_url="https://github.com/openssl/openssl/releases/download/openssl-${version}/openssl-${version}.tar.gz" ;;
        curl) source_url="https://curl.se/download/curl-${version}.tar.xz" ;;
        sqlite) source_url="https://sqlite.org/2026/sqlite-autoconf-${version}.tar.gz" ;;
        libuuid) source_url="https://www.kernel.org/pub/linux/utils/util-linux/v${version%.*}/util-linux-${version}.tar.xz" ;;
        pkgconf) source_url="https://distfiles.ariadne.space/pkgconf/pkgconf-${version}.tar.xz" ;;
        mpdecimal) source_url="https://www.bytereef.org/software/mpdecimal/releases/mpdecimal-${version}.tar.gz" ;;
        eudev) source_url="https://github.com/eudev-project/eudev/releases/download/v${version}/eudev-${version}.tar.gz" ;;
        libpng) source_url="https://github.com/pnggroup/libpng/archive/refs/tags/v${version}.tar.gz" ;;
        libjpeg-turbo) source_url="https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/${version}/libjpeg-turbo-${version}.tar.gz" ;;
        nasm) source_url="https://www.nasm.us/pub/nasm/releasebuilds/${version}/nasm-${version}.tar.xz" ;;
        ncurses-compat) source_url="https://ftp.gnu.org/gnu/ncurses/ncurses-${version}.tar.gz" ;;
        *)
            case ${package} in ncurses | readline | gdbm | bash | gperf) extension=tar.gz ;; esac
            folder=$(fetch_gnu "${package}" "${version}" "${extension}")
            [[ -n ${folder} ]] || return 0
            version=${folder##*::}
            cd "${KEZ_SYSTEM_TMP}/${folder%%::*}"
            ;;
    esac
    if [[ -n ${source_url:-} ]]; then
        fetch_system_source "${package}" "${version}" "${source_url}"
    fi
    case ${package} in
        bzip2)
            make -f Makefile-libbz2_so CC="${CC}" CFLAGS="${CFLAGS} -D_FILE_OFFSET_BITS=64"
            make -j"${KEZ_NPROC}" CC="${CC}" CFLAGS="${CFLAGS} -D_FILE_OFFSET_BITS=64"
            make install PREFIX="${KEZ_SYSTEM}"
            cp -a libbz2.so.1.0.8 "${KEZ_SYSTEM}/lib/"
            ln -sfn libbz2.so.1.0.8 "${KEZ_SYSTEM}/lib/libbz2.so.1.0"
            ln -sfn libbz2.so.1.0.8 "${KEZ_SYSTEM}/lib/libbz2.so.1"
            ln -sfn libbz2.so.1.0.8 "${KEZ_SYSTEM}/lib/libbz2.so"
            ;;
        openssl)
            ./Configure --prefix="${KEZ_SYSTEM}" --libdir=lib \
                --openssldir="${KEZ_SYSTEM}/ssl" shared no-tests
            make -j"${KEZ_NPROC}"
            make install_sw
            mkdir -p "${KEZ_SYSTEM}/ssl"
            for bundle in /etc/pki/tls/certs/ca-bundle.crt /etc/ssl/certs/ca-certificates.crt; do
                if [[ -f ${bundle} ]]; then
                    cp -L "${bundle}" "${KEZ_SYSTEM}/ssl/cert.pem"
                    break
                fi
            done
            [[ -s ${KEZ_SYSTEM}/ssl/cert.pem ]] || \
                curl --fail --location https://curl.se/ca/cacert.pem -o "${KEZ_SYSTEM}/ssl/cert.pem"
            ;;
        ncurses)
            ./configure --prefix="${KEZ_SYSTEM}" --with-shared --without-debug \
                --without-ada --enable-widec --with-termlib=tinfo --enable-pc-files \
                --with-pkg-config-libdir="${KEZ_SYSTEM}/lib/pkgconfig"
            make -j"${KEZ_NPROC}"
            make install
            ln -sfn libtinfo.so "${KEZ_SYSTEM}/lib/libtinfow.so"
            ;;
        ncurses-compat)
            # Keep both public ABIs: Bash/readline consumers can request the
            # narrow library, while Python and ccmake use ncursesw. The narrow
            # build is monolithic so it does not replace the wide tinfo library.
            ./configure --prefix="${KEZ_SYSTEM}" --with-shared --without-debug \
                --without-ada --disable-widec --without-termlib \
                --with-versioned-syms --enable-pc-files \
                --includedir="${KEZ_SYSTEM}/include/ncurses" \
                --with-pkg-config-libdir="${KEZ_SYSTEM}/lib/pkgconfig"
            make -j"${KEZ_NPROC}"
            make install
            ;;
        readline)
            # Upstream's .old backup is another DSO with the same SONAME;
            # ldconfig can prefer it over the new installation.
            sed -i '/MV.*old/d' Makefile.in
            sed -i '/{OLDSUFF}/c:' support/shlib-install
            ./configure --prefix="${KEZ_SYSTEM}" --libdir="${KEZ_SYSTEM}/lib" \
                --disable-static --with-curses
            # Readline otherwise leaves terminfo symbols unresolved, preventing
            # consumers such as Python from linking against the shared library.
            make -j"${KEZ_NPROC}" SHLIB_LIBS="-ltinfo"
            make install SHLIB_LIBS="-ltinfo"
            rm -f "${KEZ_SYSTEM}/lib/"lib{readline,history}.so.*.old
            ;;
        mpdecimal) system_configure_install --enable-shared ;;
        eudev)
            system_configure_install --disable-programs --disable-manpages \
                --disable-blkid --disable-kmod --disable-selinux --disable-systemd-hwdb
            ;;
        libpng)
            cmake -S . -B build -DCMAKE_INSTALL_PREFIX="${KEZ_SYSTEM}" \
                -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release \
                -DCMAKE_PREFIX_PATH="${KEZ_SYSTEM}" -DPNG_SHARED=ON -DPNG_STATIC=OFF \
                -DPNG_TESTS=OFF -DPNG_TOOLS=ON
            cmake --build build --parallel "${KEZ_NPROC}"
            cmake --install build
            ;;
        libjpeg-turbo)
            cmake -S . -B build -DCMAKE_INSTALL_PREFIX="${KEZ_SYSTEM}" \
                -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release \
                -DENABLE_SHARED=ON -DENABLE_STATIC=OFF -DWITH_SIMD=ON
            cmake --build build --parallel "${KEZ_NPROC}"
            cmake --install build
            ;;
        gdbm) system_configure_install --enable-libgdbm-compat ;;
        libuuid)
            system_configure_install --disable-all-programs --enable-libuuid \
                --disable-nls --without-python --without-systemd --without-udev
            ;;
        curl)
            system_configure_install --with-openssl="${KEZ_SYSTEM}" \
                --with-zlib="${KEZ_SYSTEM}" --with-zstd="${KEZ_SYSTEM}" \
                --with-ca-bundle="${KEZ_SYSTEM}/ssl/cert.pem" --without-ca-path \
                --without-libpsl --without-libidn2 --without-libssh2 --without-libssh \
                --without-librtmp --without-gssapi --without-brotli --without-nghttp2 \
                --without-ngtcp2 --without-nghttp3 --disable-ldap --disable-ldaps
            ;;
        sqlite)
            ./configure --prefix="${KEZ_SYSTEM}" --disable-static --disable-readline
            make -j"${KEZ_NPROC}"
            make install
            ;;
        # New libc headers preserve strchr's const qualifier; upstream's older
        # callers produce a warning with GCC 11, not an ABI incompatibility.
        libxcrypt) system_configure_install --disable-obsolete-api --disable-werror ;;
        expat) system_configure_install --without-docbook --without-examples --without-tests ;;
        pkgconf)
            system_configure_install --with-pkg-config-dir="${KEZ_SYSTEM}/lib/pkgconfig:${KEZ_SYSTEM}/lib64/pkgconfig:${KEZ_SYSTEM}/share/pkgconfig"
            ln -sfn pkgconf "${KEZ_SYSTEM}/bin/pkg-config"
            ;;
        bash)
            ./configure --prefix="${KEZ_SYSTEM}" --without-bash-malloc --with-curses
            make -j"${KEZ_NPROC}"
            make install
            ln -sfn bash "${KEZ_SYSTEM}/bin/sh"
            ;;
        coreutils)
            ./configure --prefix="${KEZ_SYSTEM}" --disable-nls --without-selinux \
                --disable-libcap --disable-acl --disable-xattr
            make -j"${KEZ_NPROC}"
            make install
            ;;
        grep) system_configure_install --disable-nls --disable-perl-regexp --without-selinux ;;
        sed | findutils) system_configure_install --disable-nls --without-selinux ;;
        gawk) system_configure_install --disable-nls --without-libsigsegv ;;
        tar) system_configure_install --disable-nls --without-selinux --without-posix-acls --without-xattrs ;;
        *) system_configure_install --disable-nls ;;
    esac
    record_package_version "${version}"
}
