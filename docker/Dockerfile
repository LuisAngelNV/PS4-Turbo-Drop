FROM ubuntu:20.04

ENV DEBIAN_FRONTEND=noninteractive
ENV OO_PS4_TOOLCHAIN=/opt/OpenOrbis/PS4Toolchain
ENV PATH="${OO_PS4_TOOLCHAIN}/bin/linux:${PATH}"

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
    libssl1.1 \
    libicu66 \
    && rm -rf /var/lib/apt/lists/*

COPY docker/install_openorbis.py /tmp/install_openorbis.py
RUN python3 /tmp/install_openorbis.py && rm -f /tmp/install_openorbis.py

# Clone firmware-agnostic ps4-libjbc for sandbox escape (/data and /mnt/usb0 access)
RUN git clone --depth 1 https://github.com/sleirsgoevy/ps4-libjbc.git /opt/ps4-libjbc

WORKDIR /workspace
CMD ["/bin/bash"]
