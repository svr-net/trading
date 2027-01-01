# syntax=docker/dockerfile:1
# The native tools (the strategy engine ofm_strategy, the loaders ofm_eod, the scan ofm_scan) on Alpine, built in
# layers so that a code change rebuilds only its own:
#   toolchain  Alpine with the compiler and the libraries (libgit2, libcurl, nlohmann-json, zlib): cached, never
#              rebuilt unless this list changes
#   build      the sources only (CMakeLists.txt, apps, include, backends): the layer a change rebuilds, only the
#              programs the scans run (the checks' own programs are built in the check stage)
#   check      the model's checks on a generated market (tools/check/strategy_check.sh), its encoder's (ecga_check), the scan's (ofm_scan test)
#   tools      the runtime image the scan runs: the programs (and the replay, ofm_replay) and their runtime libraries. It does not wait for
#              the checks (CI runs the check stage on every pull request; main only takes code that passed it), so the
#              scans' image builds in minutes
#   templates  the behaviour templates (bars/templates.synaptic), compiled by Synaptic's own release
#   out        just the programs, exported with --output
#
#   docker buildx build -f docker/native/Dockerfile --target tools -t ofm-tools --load .
# Alpine 3.22: libgit2 1.9 (3.20 has 1.7.2, which cannot push from a shallow clone; eod_git_check requires 1.9)
ARG ALPINE=3.22
FROM alpine:${ALPINE} AS toolchain
# An extra certificate authority only where the build's network re-signs HTTPS (a proxy): the build secret "ca", if given.
RUN --mount=type=secret,id=ca,required=false \
    if [ -f /run/secrets/ca ]; then cat /run/secrets/ca >> /etc/ssl/certs/ca-certificates.crt; fi \
 && apk add --no-cache build-base cmake ninja pkgconf libgit2-dev curl-dev nlohmann-json zlib-dev openssl-dev ca-certificates jq tzdata

FROM toolchain AS build
WORKDIR /src
COPY CMakeLists.txt ./
COPY include/ include/
COPY backends/ backends/
COPY apps/ apps/
COPY tests/ tests/
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release > /dev/null \
 && cmake --build build --target ofm_strategy ofm_eod ofm_scan ofm_replay \
 && ./build/ofm_strategy --list

FROM build AS check
COPY tools/check/strategy_check.sh tools/check/
RUN cmake --build build \
 && sh tools/check/strategy_check.sh build/ofm_strategy && build/ecga_check && build/ofm_scan test && build/eod_git_check build/eod_git build/ofm_eod \
 && QUIET=1 build/bridge_holds_check && QUIET=1 build/bridge_steps_check && build/bridge_schedule_check && build/bridge_dip_check && build/bridge_night_check && build/bridge_risk_check && build/bridge_store_check && build/bridge_mirror_check && touch /checked

# One program, linked statically: it needs nothing beside it on Alpine
FROM ubuntu:24.04 AS templates
ARG SYNAPTIC=14.6.0
RUN --mount=type=secret,id=ca,required=false \
    apt-get update > /dev/null && apt-get install -y --no-install-recommends g++ curl ca-certificates > /dev/null \
 && if [ -f /run/secrets/ca ]; then cat /run/secrets/ca >> /etc/ssl/certs/ca-certificates.crt; fi \
 && curl -fsSL "https://github.com/svr-net/synaptic/releases/download/v$SYNAPTIC/synaptic-$SYNAPTIC-linux-x86_64.tar.gz" | tar xz -C /opt && mv "/opt/synaptic-$SYNAPTIC" /opt/synaptic
WORKDIR /src
COPY week/weeks.synaptic week/rules.synaptic week/
COPY bars/templates.synaptic bars/
RUN /opt/synaptic/bin/synaptic build bars/templates.synaptic --link -static -o /templates && /templates check

FROM alpine:${ALPINE} AS tools
RUN --mount=type=secret,id=ca,required=false \
    if [ -f /run/secrets/ca ]; then cat /run/secrets/ca >> /etc/ssl/certs/ca-certificates.crt; fi \
 && apk add --no-cache libgit2 libcurl zlib libstdc++ ca-certificates
COPY --from=build /src/build/ofm_strategy /src/build/ofm_eod /src/build/ofm_scan /src/build/ofm_replay /usr/local/bin/
COPY --from=templates /templates /usr/local/bin/
WORKDIR /work

FROM scratch AS out
COPY --from=build /src/build/ofm_strategy /src/build/ofm_eod /src/build/ofm_scan /src/build/ofm_replay /
