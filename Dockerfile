# syntax=docker/dockerfile:1

# ==============================================================================
# Stage 1: Base PacBrew + OpenOrbis PS4 Toolchain + Portlibs
# Compila el daemon pscordiad (.elf/.self) y la app gráfica PSCordia (.pkg)
# ==============================================================================
FROM archlinux:base-devel AS base

ENV PACBREW=/opt/pacbrew
ENV OPENORBIS=/opt/pacbrew/ps4/openorbis
ENV OO_PS4_TOOLCHAIN=/opt/pacbrew/ps4/openorbis
ENV PS4SDK=/opt/pacbrew/ps4/openorbis
ENV DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
ENV PATH="/opt/pacbrew/ps4/openorbis/bin:/opt/pacbrew/ps4/openorbis/usr/bin:${PATH}"

# Configurar repositorio PacBrew
RUN echo "" >> /etc/pacman.conf && \
    echo "[pacbrew]" >> /etc/pacman.conf && \
    echo "SigLevel = Optional TrustAll" >> /etc/pacman.conf && \
    echo "Server = https://pacman.mydedibox.fr/pacbrew/packages/" >> /etc/pacman.conf

# Instalar toolchain OpenOrbis y portlibs requeridos para PSCordia
RUN pacman-key --init && pacman-key --populate archlinux && \
    pacman -Syu --noconfirm && \
    pacman -S --noconfirm --needed \
      git cmake ninja curl wget python perl dotnet-sdk \
      ca-certificates ttf-dejavu libxml2-legacy \
      ps4-openorbis \
      ps4-openorbis-vars \
      ps4-openorbis-pkg-config \
      ps4-openorbis-sdl2 \
      ps4-openorbis-sdl2_ttf \
      ps4-openorbis-libcurl \
      ps4-openorbis-mbedtls \
      ps4-openorbis-libopus \
      ps4-openorbis-libsodium \
      ps4-openorbis-ffmpeg \
      ps4-openorbis-zlib && \
    pacman -Scc --noconfirm && \
    rm -rf /var/cache/pacman/pkg/*

# Instalar nlohmann/json (header-only) + config CMake en el sysroot de OpenOrbis
RUN mkdir -p "${OPENORBIS}/usr/include/nlohmann" \
             "${OPENORBIS}/usr/lib/cmake/nlohmann_json" && \
    curl -fsSL "https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp" \
      -o "${OPENORBIS}/usr/include/nlohmann/json.hpp" && \
    printf 'if(NOT TARGET nlohmann_json::nlohmann_json)\n  add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED)\n  set_target_properties(nlohmann_json::nlohmann_json PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "%s/usr/include")\nendif()\nset(nlohmann_json_FOUND TRUE)\n' "${OPENORBIS}" \
      > "${OPENORBIS}/usr/lib/cmake/nlohmann_json/nlohmann_jsonConfig.cmake" && \
    printf 'set(PACKAGE_VERSION "3.11.3")\nset(PACKAGE_VERSION_EXACT FALSE)\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n' \
      > "${OPENORBIS}/usr/lib/cmake/nlohmann_json/nlohmann_jsonConfigVersion.cmake"

# Descargar módulos PRX estándar de runtime y empaquetar fuente + CA bundle
RUN mkdir -p /opt/pscordia-assets/sce_module \
             /opt/pscordia-assets/sce_sys/about \
             /opt/pscordia-assets/assets/fonts && \
    curl -fsSL "https://raw.githubusercontent.com/PacBrew/ps4-openorbis-sample/master/data/sce_module/libc.prx" \
      -o /opt/pscordia-assets/sce_module/libc.prx && \
    curl -fsSL "https://raw.githubusercontent.com/PacBrew/ps4-openorbis-sample/master/data/sce_module/libSceFios2.prx" \
      -o /opt/pscordia-assets/sce_module/libSceFios2.prx && \
    curl -fsSL "https://raw.githubusercontent.com/PacBrew/ps4-openorbis-sample/master/data/sce_sys/about/right.sprx" \
      -o /opt/pscordia-assets/sce_sys/about/right.sprx && \
    cp /usr/share/fonts/TTF/DejaVuSans.ttf /opt/pscordia-assets/assets/fonts/DejaVuSans.ttf && \
    cp /etc/ssl/certs/ca-certificates.crt /opt/pscordia-assets/assets/cacert.pem

WORKDIR /src

# ==============================================================================
# Stage 2: Con OpenSSL 3 + cisco/mlspp + discord/libdave (DAVE Voice E2EE)
# ==============================================================================
FROM base AS with-dave

# 1. Cross-compilar OpenSSL 3 estático (libcrypto.a) para OpenOrbis (FreeBSD x86_64)
RUN cd /tmp && \
    curl -fsSL "https://github.com/openssl/openssl/releases/download/openssl-3.3.2/openssl-3.3.2.tar.gz" -o openssl.tar.gz && \
    tar -xzf openssl.tar.gz && \
    cd openssl-3.3.2 && \
    bash -c 'source /opt/pacbrew/ps4/openorbis/ps4vars.sh && \
      if [ ! -f "${OPENORBIS}/include/sys/sysctl.h" ]; then \
        sed -i "s/# include <sys\/sysctl.h>//g" providers/implementations/rands/seeding/rand_unix.c; \
      fi && \
      CC="${OPENORBIS}/bin/clang" \
      AR="${OPENORBIS}/bin/llvm-ar" \
      RANLIB="${OPENORBIS}/bin/llvm-ranlib" \
      ./Configure BSD-x86_64 \
        --prefix="${OPENORBIS}/usr" \
        --openssldir="${OPENORBIS}/usr/ssl" \
        no-shared no-asm no-apps no-tests no-docs no-makedepend \
        no-dgram no-dtls no-quic no-sctp \
        no-engine no-dso no-ui-console no-async no-afalgeng no-uplink \
        -DOPENSSL_NO_SECURE_MEMORY \
        --target=x86_64-pc-freebsd12-elf \
        -D__PS4__ -D__OPENORBIS__ -D__ORBIS__ -D__BSD_VISIBLE -D_BSD_SOURCE \
        -isysroot "${OPENORBIS}" -isystem "${OPENORBIS}/include" -I"${OPENORBIS}/usr/include" \
        -fPIC -O2 && \
      make -j"$(nproc)" build_libs && \
      make install_dev' && \
    rm -rf /tmp/openssl*

# 2. Cross-compilar cisco/mlspp estático con OpenOrbis CMake
RUN cd /tmp && \
    git clone --depth 1 --branch v1.0.1 https://github.com/cisco/mlspp.git || \
    git clone --depth 1 https://github.com/cisco/mlspp.git && \
    cd mlspp && \
    find . -name CMakeLists.txt -exec sed -i 's/-Werror//g' {} + && \
    bash -c 'source /opt/pacbrew/ps4/openorbis/ps4vars.sh && \
      openorbis-cmake -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH="${OPENORBIS}/usr" \
        -DCMAKE_INSTALL_PREFIX="${OPENORBIS}/usr" \
        -DOPENSSL_ROOT_DIR="${OPENORBIS}/usr" \
        -DOPENSSL_USE_STATIC_LIBS=ON \
        -DOPENSSL_INCLUDE_DIR="${OPENORBIS}/usr/include" \
        -DOPENSSL_CRYPTO_LIBRARY="${OPENORBIS}/usr/lib/libcrypto.a" \
        -DMLS_CXX_NAMESPACE=mlspp \
        -DDISABLE_GREASE=ON \
        -DTESTING=OFF \
        -DBUILD_SHARED_LIBS=OFF && \
      cmake --build build -j"$(nproc)" && \
      cmake --install build' && \
    rm -rf /tmp/mlspp

# 3. Cross-compilar discord/libdave estático (dave.h + libdave.a)
RUN cd /tmp && \
    git clone --depth 1 https://github.com/discord/libdave.git && \
    cd libdave/cpp && \
    sed -i 's/-Werror//g' CMakeLists.txt && \
    bash -c 'source /opt/pacbrew/ps4/openorbis/ps4vars.sh && \
      openorbis-cmake -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH="${OPENORBIS}/usr" \
        -DCMAKE_INSTALL_PREFIX="${OPENORBIS}/usr" \
        -DOPENSSL_ROOT_DIR="${OPENORBIS}/usr" \
        -DOPENSSL_USE_STATIC_LIBS=ON \
        -DOPENSSL_INCLUDE_DIR="${OPENORBIS}/usr/include" \
        -DOPENSSL_CRYPTO_LIBRARY="${OPENORBIS}/usr/lib/libcrypto.a" \
        -DBUILD_SHARED_LIBS=OFF \
        -DTESTING=OFF \
        -DPERSISTENT_KEYS=OFF && \
      cmake --build build -j"$(nproc)" && \
      cmake --install build' && \
    rm -rf /tmp/libdave

WORKDIR /src
