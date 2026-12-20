FROM debian:stable
RUN apt-get update \
    && apt-get -y upgrade \
    && apt-get install -y --no-install-recommends gcc-arm-none-eabi binutils-arm-none-eabi cmake ninja-build genromfs nodejs npm \
    && apt-get clean
# The Gitea k3s runner executes JavaScript actions (actions/checkout@v4,
# actions/upload-artifact@v4) inside the job container with `node`, so the
# image must provide a node runtime (node >= 20 for actions/checkout@v4).
# node/npm are also required to run the rp2040js emulator for integration
# tests in CI.
RUN node --version
RUN useradd -ms /bin/bash agent
USER agent
WORKDIR /home/agent
