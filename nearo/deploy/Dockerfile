# nearo lease server container.
#
# The binary is pre-built outside the image (this checkout does not build
# inside docker); copy it in at build time:
#   autoninja -C out/Default nearo_lease_server
#   docker build -f nearo/deploy/Dockerfile -t nearo-lease-server \
#       --build-arg BINARY=out/Default/nearo_lease_server .
#
# Run (token is mounted read only, its path goes into the config):
#   docker run --rm -p 8787:8787 -p 40000-40031:40000-40031/udp \
#       -v /etc/nearo/token:/etc/nearo/token:ro \
#       -v $PWD/lease-server.conf:/etc/nearo/lease-server.conf:ro \
#       nearo-lease-server

FROM ubuntu:24.04

ARG BINARY=out/Default/nearo_lease_server

RUN useradd --system --no-create-home --shell /usr/sbin/nologin nearo \
    && mkdir -p /etc/nearo /var/log/nearo /usr/local/bin \
    && chown nearo:nearo /var/log/nearo \
    && chmod 750 /etc/nearo

COPY ${BINARY} /usr/local/bin/nearo_lease_server
COPY nearo/deploy/lease-server.conf.example /etc/nearo/lease-server.conf
RUN chmod 755 /usr/local/bin/nearo_lease_server \
    && chown root:nearo /etc/nearo/lease-server.conf \
    && chmod 640 /etc/nearo/lease-server.conf

USER nearo

# 8787/tcp: control plane. 40000-40031/udp: media relay, one port per
# path. Match relay_port_min/max of the config you mount.
EXPOSE 8787/tcp 40000-40031/udp

ENTRYPOINT ["/usr/local/bin/nearo_lease_server", "--config=/etc/nearo/lease-server.conf"]
