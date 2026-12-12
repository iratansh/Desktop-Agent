# ---- build ------------------------------------------------------------------
FROM ubuntu:24.04 AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake ca-certificates \
      libcurl4-openssl-dev nlohmann-json3-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY src ./src
COPY tests ./tests

RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build --target desktop-agent --parallel

# ---- runtime ----------------------------------------------------------------
FROM ubuntu:24.04

RUN apt-get update && apt-get install -y --no-install-recommends \
      libcurl4t64 ca-certificates \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /src/build/desktop-agent /usr/local/bin/desktop-agent

# Run unprivileged (the base image already ships an unprivileged `ubuntu` user).
USER ubuntu
WORKDIR /data

# Mount the folder to organize at /data. Undo journals go to
# /home/ubuntu/.desktop-agent; mount a volume there to keep them.
ENTRYPOINT ["desktop-agent", "--root", "/data"]
CMD ["--dry-run"]
