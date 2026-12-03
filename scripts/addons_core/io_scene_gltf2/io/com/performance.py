# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: Apache-2.0

from functools import cache
import os


@cache
def gltf_io_fast_enabled():
    return os.environ.get("BLENDER_VRCHAT_OPT_GLTF_IO_FAST") != "0"
