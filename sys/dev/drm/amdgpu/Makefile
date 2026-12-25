KMOD = amdgpu

# Build unconditional amdgpu sources plus x86 DCN (amdgpu & bios) and ACPI (amdgpu & acpi) sources.
AMD_SRCS != awk '$$1 == "file" && $$2 ~ /^dev\/pci\/drm\/amd\// && \
    $$3 == "amdgpu" && (NF == 3 || (NF == 5 && $$4 == "&" && ($$5 == "bios" || $$5 == "acpi"))) \
    { sub(/^dev\/pci\/drm\/amd\//, "", $$2); print $$2 }' \
    ${.CURDIR}/../imported/files.drm
AMD_UPSTREAM_SRCS = ${AMD_SRCS:Ndisplay/amdgpu_dm/dc_fpu.c}
AMD_FPU_SRCS != awk '$$1 == "file" && \
    ($$2 ~ /^dev\/pci\/drm\/amd\/display\/dc\/(dml|dml2)\// || \
     $$2 == "dev/pci/drm/amd/display/dc/soc_and_ip_translator/dcn401/dcn401_soc_and_ip_translator.c") && \
    $$2 !~ /\/(dml21_wrapper|dml2_dc_resource_mgmt)\.c$$/ && \
    $$3 == "amdgpu" && NF == 5 && $$4 == "&" && $$5 == "bios" \
    { sub(/^dev\/pci\/drm\/amd\//, "", $$2); print $$2 }' \
    ${.CURDIR}/../imported/files.drm

AMD_SRC_ROOT = ${.CURDIR}/../imported/amd
.PATH: ${.CURDIR}/../native/amdgpu

SRCS = ${AMD_UPSTREAM_SRCS:T}
SRCS += dc_fpu.c amdgpu_vm_dfly.c
SRCS += opt_ddb.h opt_drm.h opt_acpi.h bus_if.h device_if.h pci_if.h isa_if.h

# files.drm selects this dce_clk_mgr.c over display/dc/dce/dce_clk_mgr.c.
.PATH: ${AMD_SRC_ROOT}/display/dc/clk_mgr/dce100
.PATH: ${AMD_UPSTREAM_SRCS:H:O:u:S,^,${AMD_SRC_ROOT}/,}

KCFLAGS += -I${.CURDIR}/../native/amdgpu
.include "../drm.mk"
KCFLAGS += -I${DRM_ROOT}/imported/include/uapi/drm
.for dir in amdgpu include include/asic_reg display display/include \
    display/dc display/dc/clk_mgr display/dc/resource display/dc/hwss \
    display/dc/hubp display/dc/dsc display/dc/inc display/dc/inc/hw display/amdgpu_dm \
    display/dc/dml display/dc/dml2 display/dc/dml2/dml21 display/dc/dml2/dml21/inc \
    display/dc/dml2/dml21/inc/bounding_boxes display/dc/dml2/dml21/src/dml2_core \
    display/dc/dml2/dml21/src/dml2_dpmm display/dc/dml2/dml21/src/dml2_mcg \
    display/dc/dml2/dml21/src/dml2_pmo display/dc/dml2/dml21/src/dml2_standalone_libraries \
    display/dc/dml2/dml21/src/dml2_top display/dc/dml2/dml21/src/inc \
    display/dc/sspl display/dc/dpp display/dc/dccg display/dc/dio display/dc/hpo \
    display/dc/hubbub display/dc/mmhubbub display/dc/mpc display/dc/opp display/dc/optc \
    display/dc/pg display/dc/dwb display/dc/soc_and_ip_translator \
    display/modules/hdcp display/modules/inc display/modules/freesync display/modules/color \
    display/dmub/inc pm/inc pm/legacy-dpm pm/powerplay/inc pm/powerplay/hwmgr \
    pm/powerplay/smumgr pm/swsmu pm/swsmu/inc pm/swsmu/inc/pmfw_if \
    pm/swsmu/smu11 pm/swsmu/smu12 pm/swsmu/smu13 pm/swsmu/smu14
KCFLAGS += -I${AMD_SRC_ROOT}/${dir}
.endfor
KCFLAGS += -include ${.CURDIR}/../native/amdgpu/amdgpu_dfly.h
MKDEP += -include ${.CURDIR}/../native/amdgpu/amdgpu_dfly.h
KCFLAGS += -DKBUILD_MODNAME=\"${KMOD}\"

# RAS declares attributes outside the Linux-only sysfs callback block.
SYSFS_amdgpu_ras.o = -DDRM_SYSFS_METADATA_ONLY
KCFLAGS += ${SYSFS_${.TARGET:T}}

# Imported OpenBSD/Linux DRM sources; suppress upstream warning noise instead
# of patching dozens of files individually.
KCFLAGS += -Wno-redundant-decls -Wno-format
KCFLAGS += -Wno-unused-function -Wno-unused-variable -Wno-unused-const-variable
KCFLAGS += -Wno-unused-but-set-variable -Wno-maybe-uninitialized -Wno-missing-prototypes

# DML runs inside DC_FP_START/END. Trap frames guarantee only 8-byte
# alignment, so SSE spills must not assume a 16-byte stack boundary.
.for _src in ${AMD_FPU_SRCS}
FPU_${_src:T:R}.o = -mhard-float -msse -msse2 -mpreferred-stack-boundary=3
.endfor
KCFLAGS += ${FPU_${.TARGET:T}}

.include <bsd.kmod.mk>
