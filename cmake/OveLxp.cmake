# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Resolve OVE_LXP_DIR when the caller did not pass -DOVE_LXP_DIR=...
# Precedence:
#   1. Already-set OVE_LXP_DIR (e.g. -DOVE_LXP_DIR=...)
#   2. $ENV{OVE_LXP_DIR} if non-empty
#   3. <ove_root>/output/dev/lxp when <ove_root>/output/lxp-dev/.ove-dev exists
#   4. <ove_root>/dl/lxp when it exists (updated by `ove lxp --finish`)
#   5. ${OVE_DL_DIR}/lxp when OVE_DL_DIR is defined and ${OVE_DL_DIR}/lxp exists
#   6. <ove_root>/dl/lxp

macro(ove_resolve_lxp_dir _ove_root)
    if(NOT OVE_LXP_DIR)
        if(DEFINED ENV{OVE_LXP_DIR} AND NOT "$ENV{OVE_LXP_DIR}" STREQUAL "")
            set(OVE_LXP_DIR "$ENV{OVE_LXP_DIR}")
        elseif(EXISTS "${_ove_root}/output/lxp-dev/.ove-dev")
            set(OVE_LXP_DIR "${_ove_root}/output/dev/lxp")
        elseif(EXISTS "${_ove_root}/dl/lxp")
            set(OVE_LXP_DIR "${_ove_root}/dl/lxp")
        elseif(DEFINED OVE_DL_DIR AND EXISTS "${OVE_DL_DIR}/lxp")
            set(OVE_LXP_DIR "${OVE_DL_DIR}/lxp")
        else()
            set(OVE_LXP_DIR "${_ove_root}/dl/lxp")
        endif()
    endif()
endmacro()
