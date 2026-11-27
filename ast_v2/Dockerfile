# syntax=docker/dockerfile:1
#
# hxast v2 on Linux. Build from the repository root (hxast uses the Helios sources in ../src and ../include):
#
#   docker build -f ast_v2/Dockerfile -t hxast .
#   docker run --rm -p 8787:8787 -v "$PWD:/repos/helios" -e GEMINI_API_KEY hxast
#       then open the printed http://127.0.0.1:8787/?t=... URL and give /repos/helios as the folder
#   docker run --rm -i -v "$PWD:/repos/helios" hxast -C /repos/helios mcp      (MCP server on stdio)
#
# The image also carries the unmodified Helios master_node and worker_node, for 'hxast plan-helios'.

############################ build and test
FROM ubuntu:24.04 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake git ca-certificates pkg-config \
        libssl-dev zlib1g-dev libzmq3-dev cppzmq-dev \
        jq curl \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY include/ include/
COPY src/ src/
COPY ast_v2/ ast_v2/
RUN cmake -S ast_v2 -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build --parallel 4 \
    && test -x build/hxast && test -x build/master_node && test -x build/worker_node
# The whole test suite, including a real Helios cluster run (master + two workers inside this container).
RUN git config --global user.email build@hxast && git config --global user.name build \
    && cd build && ctest --output-on-failure

############################ runtime
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends git ca-certificates libssl3 zlib1g libzmq5 \
    && rm -rf /var/lib/apt/lists/* \
    # repositories are mounted from the host and owned by another user id
    && git config --system --add safe.directory '*'
COPY --from=build /src/build/hxast /src/build/master_node /src/build/worker_node /usr/local/bin/
WORKDIR /repos
EXPOSE 8787
ENTRYPOINT ["hxast"]
CMD ["serve", "--bind", "0.0.0.0", "--port", "8787"]
