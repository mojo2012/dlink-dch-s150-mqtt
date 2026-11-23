# Reproduzierbare Build-Umgebung (z.B. fuer macOS/Windows)
FROM ubuntu:24.04
RUN apt-get update \
 && apt-get install -y --no-install-recommends python3 python3-pip squashfs-tools unzip ca-certificates \
 && rm -rf /var/lib/apt/lists/*
RUN pip3 install --break-system-packages ziglang==0.17.1
WORKDIR /work
ENTRYPOINT ["/work/build.sh"]
