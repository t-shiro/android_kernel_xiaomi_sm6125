# Lenovo d-42A kernel tree

This repository contains the active LineageOS 21 kernel source used for the Lenovo d-42A / ELF-8605L (`d42a`) port.

## Companion repositories

- `device/lenovo/d42a`
- `hardware/lenovo`
- `vendor/lenovo/d42a`

The published kernel, device, and vendor branches are expected to stay aligned.

## Scope of this tree

- Qualcomm SM6125 / trinket-based Lenovo d-42A kernel bring-up
- d42a-specific power, battery, ADC, and camera-path changes
- the current runtime kernel config used by the LineageOS 21 port

## Build notes

Build this kernel only with the matching device/vendor/hardware trees and the expected Android 14 / LineageOS 21 platform checkout.

This tree is currently meant to be fetched by `breakfast d42a` through
`device/lenovo/d42a/lineage.dependencies`, even though the backing git repository
name remains `android_kernel_xiaomi_sm6125`.

## Publishing hygiene

- Do not commit generated kernel build output.
- Keep experimental local artifacts out of the repository; the top-level `.gitignore` already covers standard kernel outputs.
- Publish this tree together with the matching device/vendor updates so downstream users get a coherent source set.
