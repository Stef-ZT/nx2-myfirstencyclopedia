# Linux test/tools environment: gcc for the headless test build, python3 + capstone for the analysis tools.
#   docker build -t lk-tools -f docker/tools.Dockerfile docker
FROM docker.io/library/debian:trixie-slim
RUN apt-get update && \
    apt-get install -y --no-install-recommends gcc libc6-dev make python3 python3-capstone && \
    rm -rf /var/lib/apt/lists/*
