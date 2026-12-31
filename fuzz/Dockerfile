# syntax=docker/dockerfile:1.29.0@sha256:572cebbc2b15e6f84c077742952674889cb63cd5e9b80abdffcbe587b6f19183
ARG TOOLCHAIN_IMAGE=erikslund-http-build

# Only fuzzing needs LLVM's prebuilt libFuzzer runtime, so the toolchain image does not carry it.
FROM ${TOOLCHAIN_IMAGE}

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        libclang-rt-23-dev \
    && rm -rf /var/lib/apt/lists/*

COPY campaign.sh /usr/local/bin/fuzz-campaign.sh
RUN chmod +x /usr/local/bin/fuzz-campaign.sh

ENTRYPOINT ["/usr/local/bin/fuzz-campaign.sh"]
