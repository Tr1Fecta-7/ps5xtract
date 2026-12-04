# PS5 payload SDK in a container, for `make docker` and CI.
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq bash clang-18 lld-18 llvm-18 wget unzip make python3 python3-pyelftools python3-jsonschema python3-jinja2 >/dev/null \
 && rm -rf /var/lib/apt/lists/*
RUN wget -q https://github.com/ps5-payload-dev/sdk/releases/download/v0.50/ps5-payload-sdk.zip -O /tmp/sdk.zip \
 && unzip -q /tmp/sdk.zip -d /opt && rm /tmp/sdk.zip
ENV PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
ENV LLVM_CONFIG=/usr/bin/llvm-config-18
WORKDIR /src
