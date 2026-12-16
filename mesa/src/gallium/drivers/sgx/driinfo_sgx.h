/* sgx-specific driconf options */

DRI_CONF_SECTION_QUALITY
   DRI_CONF_OPT_B(sgx_shadow_pcf, false,
                  "Filter a LINEAR shadow sample's four compares in the shader (percentage closer), about 4x the cost of one compare")
DRI_CONF_SECTION_END
