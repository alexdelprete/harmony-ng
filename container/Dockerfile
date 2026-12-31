# Harmony-NG's Hub install tools with what they need, for a computer that has only Docker (a NAS, a
# home server, a Raspberry Pi). How to use it: docs/FIRST_INSTALL_HUB.md, "In a container".
#
#   docker build --build-arg VERSION=4.1.3 -t harmony-ng-tools container
#
# It holds the Hub archive of that release as it was published, and no key. Only container/ is the
# build context: nothing of the checkout goes in.

# python:3.13-alpine3.22, for every architecture
ARG BASE=python:3.13-alpine3.22@sha256:e81548ac35b07a3bd4805f275107592ef458b1e893c0e04d45aedaa19416cca5

FROM ${BASE} AS bundle
# the release, without the v
ARG VERSION
ARG RELEASES=https://github.com/Harmony-NG/harmony-ng/releases/download
ADD ${RELEASES}/v${VERSION}/sha256sums.txt ${RELEASES}/v${VERSION}/harmony-hub-v${VERSION}.tar.gz /release/
WORKDIR /release
RUN grep " harmony-hub-v${VERSION}\.tar\.gz$" sha256sums.txt > hub.sha256 \
    && sha256sum -c hub.sha256 \
    && mkdir /bundle \
    && tar -xzf "harmony-hub-v${VERSION}.tar.gz" -C /bundle --no-same-owner \
    && chmod -R a+rX /bundle

FROM ${BASE}
ARG VERSION
LABEL org.opencontainers.image.title="Harmony-NG Hub install tools" \
      org.opencontainers.image.source="https://github.com/Harmony-NG/harmony-ng" \
      org.opencontainers.image.version="${VERSION}"
# The OpenSSH client the tools run, 7-Zip for the icon archive, tini to pass a stop on (below).
# ssh refuses a user id that has no name: entrypoint.sh adds the one of docker run --user to
# /etc/passwd. Nothing in the image runs as another user, so writing there gives no rights.
RUN apk add --no-cache 7zip openssh-client-default tini \
    && adduser -D -u 1000 -h /data hub \
    && chmod 666 /etc/passwd
COPY --from=bundle /bundle /opt/harmony-ng
COPY --chmod=755 entrypoint.sh /usr/local/bin/
# deploy_hub.py builds icons.tar.gz next to itself for a Hub that has none
RUN chmod 1777 /opt/harmony-ng
# Keys and host keys (/data/.ssh) and backups: the folder of the user
ENV HOME=/data HNG_BACKUP_DIR=/data/backups PYTHONDONTWRITEBYTECODE=1
WORKDIR /opt/harmony-ng
USER hub
# docker stop as Ctrl+C, to the installer and the tool it runs (-g), as in a terminal: the tools
# hold it while they write the Hub's system
STOPSIGNAL SIGINT
ENTRYPOINT ["tini", "-g", "--", "entrypoint.sh"]
CMD ["python", "tools/install_hub.py"]
