FROM ubuntu:22.04

ENV DEBIAN_FRONTEND=noninteractive
ENV OO_PS4_TOOLCHAIN=/opt/OpenOrbis/PS4Toolchain
ENV PATH="${OO_PS4_TOOLCHAIN}/bin/linux:${PATH}"
ENV DOTNET_ROLL_FORWARD=Major

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    build-essential \
    clang \
    lld \
    git \
    curl \
    wget \
    unzip \
    tar \
    python3 \
    dotnet-runtime-6.0 \
    libssl3 \
    && rm -rf /var/lib/apt/lists/*

# Install latest OpenOrbis PS4 Toolchain release dynamically via GitHub API
RUN mkdir -p "${OO_PS4_TOOLCHAIN}" && \
    RELEASE_JSON=$(curl -fsSL https://api.github.com/repos/OpenOrbis/OpenOrbis-PS4-Toolchain/releases/latest) && \
    ASSET_URL=$(python3 -c 'import json,sys; d=json.loads(sys.stdin.read()); assets=d.get("assets",[]); urls=[a["browser_download_url"] for a in assets if a["name"].endswith(".tar.gz") or "linux" in a["name"].lower()]; print(urls[0] if urls else "")' <<< "${RELEASE_JSON}") && \
    echo "Downloading OpenOrbis from: ${ASSET_URL}" && \
    curl -fsSL "${ASSET_URL}" -o /tmp/oo_toolchain.tar.gz && \
    tar -xzf /tmp/oo_toolchain.tar.gz -C "${OO_PS4_TOOLCHAIN}" && \
    rm -f /tmp/oo_toolchain.tar.gz && \
    if [ -d "${OO_PS4_TOOLCHAIN}/OpenOrbis/PS4Toolchain" ]; then \
        cp -a "${OO_PS4_TOOLCHAIN}/OpenOrbis/PS4Toolchain/." "${OO_PS4_TOOLCHAIN}/" && \
        rm -rf "${OO_PS4_TOOLCHAIN}/OpenOrbis"; \
    fi

# Clone firmware-agnostic ps4-libjbc for sandbox escape (/data and /mnt/usb0 access)
RUN git clone --depth 1 https://github.com/sleirsgoevy/ps4-libjbc.git /opt/ps4-libjbc

WORKDIR /workspace
CMD ["/bin/bash"]
