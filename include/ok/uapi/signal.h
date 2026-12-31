/*
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#ifndef OK_UAPI_SIGNAL_H
#define OK_UAPI_SIGNAL_H

/* Native signal numbers are independent of the selected Linux personality. */
#define OK_SIGKILL 9
#define OK_SIGTERM 15
#define OK_NATIVE_SIGNAL_MAX 64
#define OK_NATIVE_TERMINATION_VERSION 1

#endif
