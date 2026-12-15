FROM ubuntu:24.04 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    g++ cmake ninja-build pkg-config libssl-dev libgrpc++-dev protobuf-compiler-grpc \
    libprotobuf-dev librocksdb-dev libfuse3-dev libcpp-httplib-dev libzstd-dev \
    python3-grpc-tools python3-grpcio && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release && \
    cmake --build /build -j 3 && ctest --test-dir /build --output-on-failure

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends \
    libgrpc++1.51t64 libprotobuf32t64 librocksdb8.9 libcpp-httplib0.14t64 libzstd1 \
    fuse3 python3-grpcio python3-protobuf && rm -rf /var/lib/apt/lists/* && \
    mkdir -p /data /mnt/nebula && chown 10001:10001 /data /mnt/nebula
COPY --from=build /build/nebula-meta /build/nebula-disk /build/nebulafs /usr/local/bin/
COPY --from=build /build/nebula_pb2*.py /opt/nebula/
COPY scheduler/ /opt/nebula/
USER 10001:10001
WORKDIR /data
ENV PYTHONDONTWRITEBYTECODE=1
CMD ["nebula-meta"]
