# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The DragonFly Project.  All rights reserved.

SUBDIR = drm

.if ${MACHINE_ARCH} == "x86_64"
SUBDIR += i915 amdgpu
.endif

.include <bsd.obj.mk>
