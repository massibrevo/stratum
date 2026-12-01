FROM gcc:14-bookworm@sha256:5e927c284bf55a7dc796262e311a0703344f62f41f5621eb56843111b1d37e15 AS build
ARG TARGETARCH
RUN set -eu; \
    case "$TARGETARCH" in \
        amd64) cmake_arch=x86_64; cmake_sha=5a1133ff103c71eb5120e2cc3de922733e7d8a26a98ae716397e8676adb367bf ;; \
        arm64) cmake_arch=aarch64; cmake_sha=b4cc788d63112b2749b40627e719eb5d3b8ed8f00c36d77189f4019cfe64bc9e ;; \
        *) printf 'Unsupported build architecture: %s\n' "$TARGETARCH" >&2; exit 1 ;; \
    esac; \
    cmake_archive="cmake-3.31.6-linux-$cmake_arch.tar.gz"; \
    curl -fsSL --retry 3 "https://github.com/Kitware/CMake/releases/download/v3.31.6/$cmake_archive" -o "/tmp/$cmake_archive"; \
    printf '%s  %s\n' "$cmake_sha" "/tmp/$cmake_archive" | sha256sum --check; \
    mkdir /opt/cmake; \
    tar -xzf "/tmp/$cmake_archive" -C /opt/cmake --strip-components=1; \
    rm "/tmp/$cmake_archive"
WORKDIR /src
COPY . .
RUN /opt/cmake/bin/cmake -S . -B /build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/stratum \
      -DSTRATUM_WARNINGS_AS_ERRORS=ON "-DCMAKE_EXE_LINKER_FLAGS=-static-libstdc++ -static-libgcc" \
    && /opt/cmake/bin/cmake --build /build --parallel 2 \
    && /opt/cmake/bin/cmake --install /build

FROM python:3.12-slim-bookworm@sha256:44cf1793efa7c7a476bb0f2cff81443f4a072c90c1cb127e2924933daa3e8c64 AS runtime
RUN install -d -o 10001 -g 10001 /data
COPY --from=build /opt/stratum/bin/stratum /usr/local/bin/stratum
COPY --from=build /opt/stratum/share/stratum/workbench /opt/stratum/workbench
COPY LICENSE /usr/share/licenses/stratum/LICENSE
ENV PYTHONDONTWRITEBYTECODE=1
USER 10001:10001
WORKDIR /data
RUN stratum --version
EXPOSE 8675
CMD ["python3", "/opt/stratum/workbench/server.py", "--container", "--db", "/data/database"]
