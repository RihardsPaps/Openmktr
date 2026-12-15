# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
# External comparison prerequisites only; never part of the GNU-free core.
# Supply an immutable local image built with validation/ninja/Dockerfile.current.
ARG BASE_IMAGE=openmktr-campaign-current
FROM ${BASE_IMAGE}
RUN apk add --no-cache qemu-system-x86_64=11.0.1-r0 qemu-system-aarch64=11.0.1-r0
# Flex's compiled fallback is absolute on this external host.
RUN if [ ! -e /usr/bin/m4 ]; then ln -s /usr/bin/gm4 /usr/bin/m4; fi
WORKDIR /campaign
ENTRYPOINT []
CMD ["/bin/sh"]
