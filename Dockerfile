# ==================== Stage 1: Builder ====================
FROM ubuntu:20.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY include ./include
COPY src ./src

RUN mkdir -p build/release \
    && cd build/release \
    && cmake -DCMAKE_BUILD_TYPE=Release -DENABLE_ASAN=OFF /src \
    && cmake --build . -- -j"$(nproc)"

# ==================== Stage 2: Minimal Runtime ====================
FROM ubuntu:20.04 AS runtime

RUN useradd --system --no-create-home --shell /usr/sbin/nologin appuser

WORKDIR /app
COPY --from=builder /src/build/release/server /app/server
COPY www /app/www
COPY config/server.conf /app/config/server.conf

RUN mkdir -p /app/logs && chown -R appuser:appuser /app

USER appuser
EXPOSE 8080

ENTRYPOINT ["/app/server", "--config", "/app/config/server.conf"]
