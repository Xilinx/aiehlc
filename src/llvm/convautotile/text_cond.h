/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#pragma once

#include <string>

namespace convautotile {

std::string blankComments(const std::string &src);

int resolveConditionals(std::string &src);

std::string resolveConditionalsText(const std::string &src, int *decided = nullptr);

} // namespace convautotile
