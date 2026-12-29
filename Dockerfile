# syntax=docker/dockerfile:1

FROM alpine:3.22 AS build
RUN apk add --no-cache build-base
COPY root/ /root-layer/
COPY src/supervisor.c /tmp/supervisor.c
RUN cc -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -static -s /tmp/supervisor.c \
    -o /root-layer/usr/local/lib/plex-h265-low-power/supervisor

FROM scratch

LABEL maintainer="alxgarci" \
    org.opencontainers.image.source="https://github.com/alxgarci/docker-mods" \
    org.opencontainers.image.description="Intel VDEnc for HEVC encoding in LinuxServer Plex"

COPY --from=build /root-layer/ /
