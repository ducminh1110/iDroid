// SPDX-License-Identifier: GPL-3.0-or-later

//go:build !(linux && arm64 && cgo)

package main

// pacgaByCore knows nothing of the device a cache is prepared for elsewhere: `fwprep job` asks its
// cores before a boot.
func pacgaByCore() []coreCode { return nil }
