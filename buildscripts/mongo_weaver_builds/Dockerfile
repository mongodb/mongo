# Upstream Weaver v0.28.0, pinned to the commit that the release tag resolves to.
FROM scratch AS source
ADD --checksum=sha256:ec05d16cf31126ae606721867cde8ffa446a86e915873a4e05f62ee0cc202848 \
    https://codeload.github.com/open-telemetry/weaver/tar.gz/51a5bf95bdbb2e20fb6e16638e6bbe7dde911e93 \
    /weaver.tar.gz

# The upstream CLI embeds its web UI. Build the web assets on the builder's native platform.
FROM --platform=$BUILDPLATFORM node:24-alpine@sha256:0b019592717d952c939500c73f855a8441f7b6d0b9ad4b4cdcaf086c7de477c4 AS ui
COPY --from=source /weaver.tar.gz /tmp/weaver.tar.gz
WORKDIR /src/weaver
RUN tar -xzf /tmp/weaver.tar.gz --strip-components=1
WORKDIR /src/weaver/ui
ENV CI=true SOURCE_DATE_EPOCH=1791997510
RUN corepack pnpm install --frozen-lockfile
RUN --network=none corepack pnpm run build

FROM alpine:3.24.4@sha256:f59abe656b692d901e184be3445e084786602108599d2a51d229c0f5a48c71bf AS build
ARG TARGETARCH
COPY packages/${TARGETARCH}.lock /tmp/packages.lock

# Install exactly the signed APKs listed in the lockfile, including dependencies.
RUN set -eu; \
    mkdir /tmp/apks; \
    cd /tmp/apks; \
    while read -r checksum url; do \
        package="${url##*/}"; \
        wget -q -O "$package" "$url"; \
        printf '%s  %s\n' "$checksum" "$package"; \
    done < /tmp/packages.lock > checksums; \
    sha256sum -c checksums; \
    apk add --no-network ./*.apk; \
    rm -rf /tmp/apks /tmp/packages.lock

COPY --from=source /weaver.tar.gz /tmp/weaver.tar.gz
WORKDIR /src/weaver
RUN tar -xzf /tmp/weaver.tar.gz --strip-components=1 && rm /tmp/weaver.tar.gz

# Alpine's s390x Cargo and rustc use Scudo, which needs low virtual addresses under QEMU.
ENV QEMU_RESERVED_VA=64G
RUN cargo fetch --locked
# Weaver's freshness check can warn here because node_modules stays in the UI stage.
COPY --from=ui /src/weaver/ui/dist/ ui/dist/

ARG JOBS=4
ENV LC_ALL=C SOURCE_DATE_EPOCH=1791997510 CARGO_INCREMENTAL=0 OPENSSL_STATIC=1
RUN --network=none set -eu; \
    rust_host=$(rustc --version --verbose | sed -n 's/^host: //p'); \
    RUSTFLAGS='-C target-feature=+crt-static' cargo build --frozen --profile dist --bin weaver \
        --target "$rust_host" --jobs "$JOBS" --no-default-features --features crypto-openssl; \
    install -m 0755 "target/$rust_host/dist/weaver" /tmp/weaver; \
    rm -rf target

RUN --network=none set -eu; \
    case "$TARGETARCH" in \
        ppc64le) archive_root=powerpc64le-unknown-linux-musl; machine='PowerPC64'; endian='little endian' ;; \
        s390x) archive_root=s390x-unknown-linux-musl; machine='IBM S/390'; endian='big endian' ;; \
        *) echo "Unsupported Docker architecture: $TARGETARCH" >&2; exit 1 ;; \
    esac; \
    binary=/tmp/weaver; \
    readelf --file-header --program-headers --dynamic "$binary" > /tmp/weaver.elf; \
    grep -Eq "Machine:[[:space:]]+$machine$" /tmp/weaver.elf; \
    grep -Eq "Data:.*$endian$" /tmp/weaver.elf; \
    if grep -Eq 'INTERP|\(NEEDED\)' /tmp/weaver.elf; then \
        echo 'Weaver has a dynamic loader or shared-library dependencies' >&2; exit 1; \
    fi; \
    "$binary" --version; \
    fixture=crates/weaver_codegen_test; \
    "$binary" registry generate rust --registry "$fixture/semconv_registry" \
        --templates "$fixture/templates" --skip-policies /tmp/generated; \
    test -s /tmp/generated/attributes/mod.rs; \
    install -D -m 0755 "$binary" "/tmp/release/$archive_root/weaver"; \
    mkdir /out; \
    cd /out; \
    archive="weaver-$archive_root.tar.xz"; \
    tar --sort=name --format=ustar --mtime="@$SOURCE_DATE_EPOCH" --owner=0 --group=0 \
        --numeric-owner -cJf "$archive" -C /tmp/release "$archive_root"; \
    sha256sum "$archive" > "$archive.sha256"

FROM scratch AS artifacts
COPY --from=build /out/ /
