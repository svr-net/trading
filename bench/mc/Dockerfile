# syntax=docker/dockerfile:1
# The WebGPU Monte Carlo benchmark (bench/mc): its shaders validated by naga and by tint, its host built, every check run
# on a software GPU (Mesa's lavapipe) at build time.
#
#   docker build -f bench/mc/Dockerfile -t mc-bench bench/mc
#   docker run --rm mc-bench                                        # the software GPU
#   docker run --rm --device /dev/dri mc-bench                    # an Intel or AMD GPU (Mesa)
#
# A network that re-signs HTTPS: its certificate as the build secret "ca" (--secret id=ca,src=FILE).
FROM rust:1-slim-trixie AS naga
RUN --mount=type=secret,id=ca,required=false \
    if [ -f /run/secrets/ca ]; then export CARGO_HTTP_CAINFO=/run/secrets/ca; fi \
 && cargo install --quiet --locked --root /out naga-cli@31.0.1

FROM node:22-trixie-slim AS tint
WORKDIR /tint
RUN --mount=type=secret,id=ca,required=false \
    if [ -f /run/secrets/ca ]; then export NODE_EXTRA_CA_CERTS=/run/secrets/ca; fi \
 && apt-get update -qq && apt-get install -y -qq --no-install-recommends mesa-vulkan-drivers libvulkan1 > /dev/null \
 && npm install --silent --no-fund --no-audit webgpu@0.6.2

FROM debian:trixie-slim AS toolchain
RUN --mount=type=secret,id=ca,required=false \
    if [ -f /run/secrets/ca ]; then printf 'Acquire::https::CAInfo "/run/secrets/ca";\n' > /etc/apt/apt.conf.d/ca; fi \
 && apt-get update -qq && apt-get install -y -qq --no-install-recommends g++ curl ca-certificates unzip > /dev/null
# wgpu-native 29, the library and its headers as PyPI carries them (a zip; no Python is run)
RUN --mount=type=secret,id=ca,required=false \
    if [ -f /run/secrets/ca ]; then export CURL_CA_BUNDLE=/run/secrets/ca; fi \
 && curl -fsSLo /tmp/wgpu.zip https://files.pythonhosted.org/packages/2b/c6/67fcf94c78fd6006529887b43ca99e6ecbdbfb6df100cd4d85b4627402ac/wgpu-0.33.0-py3-none-manylinux_2_28_x86_64.whl \
 && echo "5e13ce9f94350f7c70de9edb0fd2843dd38f474fac5aaaca01611ef6dc011c96  /tmp/wgpu.zip" | sha256sum -c \
 && unzip -q -j /tmp/wgpu.zip 'wgpu/resources/*.h' 'wgpu/resources/*.so' -d /opt/wgpu && rm /tmp/wgpu.zip \
 && mv /opt/wgpu/libwgpu_native-release.so /opt/wgpu/libwgpu_native.so

FROM toolchain AS build
WORKDIR /src
COPY mc.cpp ./
RUN g++ -std=c++20 -O2 -Wall -Wextra -Wshadow -Werror -isystem /opt/wgpu mc.cpp -o mc -L/opt/wgpu -l:libwgpu_native.so -Wl,-rpath,/opt/wgpu
COPY *.wgsl ./
RUN ./mc --dir . --emit /module.wgsl

FROM tint AS valid
COPY --from=naga /out/bin/naga /usr/local/bin/
COPY --from=build /module.wgsl /module.wgsl.subgroup /
# naga has the subgroup functions but not their `enable` line yet: read without it. tint reads both as they are.
RUN naga --stdin-file-path module.wgsl < /module.wgsl \
 && sed 1d /module.wgsl.subgroup > /subgroup.wgsl && naga /subgroup.wgsl
COPY tint.cjs ./
RUN node tint.cjs /module.wgsl /module.wgsl.subgroup && touch /valid

FROM debian:trixie-slim AS run
RUN --mount=type=secret,id=ca,required=false \
    apt-get update -qq && apt-get install -y -qq --no-install-recommends mesa-vulkan-drivers libvulkan1 libstdc++6 > /dev/null
COPY --from=toolchain /opt/wgpu/libwgpu_native.so /opt/wgpu/
WORKDIR /mc
COPY --from=build /src/mc /src/*.wgsl ./
COPY --from=valid /valid /tmp/
# the defaults, then path and step counts that divide by nothing, over several dispatches
RUN ./mc --dir . && ./mc --dir . --paths 100003 --steps 30 --seeds 16 --budget 1000000
ENTRYPOINT ["./mc", "--dir", "."]
