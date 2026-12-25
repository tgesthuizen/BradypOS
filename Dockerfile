FROM debian:stable
RUN apt-get update \
    && apt-get -y upgrade \
    && apt-get install -y --no-install-recommends gcc-arm-none-eabi binutils-arm-none-eabi cmake ninja-build genromfs nodejs npm wget ccache python3 python3-yaml \
    && apt-get clean

# ccache configuration: compressed cache, 2G max size. The CI workflows
# set CCACHE_DIR to a actions/cache-persisted directory; these defaults
# apply when CCACHE_DIR is not overridden.
RUN ccache --set-config=compression=true \
    && ccache --set-config=compression_level=6 \
    && ccache --set-config=max_size=2G \
    && ccache --version
# The Gitea k3s runner executes JavaScript actions (actions/checkout@v4,
# actions/upload-artifact@v4) inside the job container with `node`, so the
# image must provide a node runtime (node >= 20 for actions/checkout@v4).
# node/npm are also required to run the rp2040js emulator for integration
# tests in CI.
RUN node --version

# rp2040js emulator (wokwi) for running the BradypOS integration tests in
# CI. Pinned version; the integration test runner imports the TypeScript
# sources directly via tsx, so no build step is needed. Installed at
# /opt/rp2040js, which is the default RP2040JS_HOME of the CI workflow.
ARG RPJS_VER=1.4.4
RUN wget -O /tmp/rp2040js.tar.gz "https://github.com/wokwi/rp2040js/archive/refs/tags/v${RPJS_VER}.tar.gz" \
    && mkdir -p /opt/rp2040js \
    && tar -xzf /tmp/rp2040js.tar.gz -C /opt/rp2040js --strip-components=1 \
    && rm /tmp/rp2040js.tar.gz \
    && cd /opt/rp2040js \
    && npm install --ignore-scripts \
    && npm install -g tsx \
    && npm cache clean --force \
    && tsx --version

RUN useradd -ms /bin/bash agent
USER agent
WORKDIR /home/agent
