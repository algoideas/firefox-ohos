#!/bin/bash
# openharmony/hap/sign.sh — sign the HAP with the OpenHarmony public test
# certificate.  Invoked by scripts/build-hap.sh.
set -x

root_path="$(dirname "$(readlink -f "$0")")"
sdk_path="${OHOS_BASE_SDK_HOME:-$HOME/tools/openharmony/Sdk}"
sign_tool_path="${sdk_path}/18/toolchains/lib"
nosign_hap_path="${root_path}/entry/build/default/outputs/default/entry-default-unsigned.hap"
sign_hap_path="${root_path}/entry/build/default/outputs/default/entry-default-signed.hap"
profile_path="${root_path}/signature"

if [ ! -f "${profile_path}/Firefox.p7b" ]; then
    java -jar "${sign_tool_path}/hap-sign-tool.jar" sign-profile \
        -keyAlias "openharmony application profile release" \
        -signAlg "SHA256withECDSA" -mode "localSign" \
        -profileCertFile "${sign_tool_path}/OpenHarmonyProfileRelease.pem" \
        -inFile "${profile_path}/UnsgnedReleasedProfileTemplate.json" \
        -keystoreFile "${sign_tool_path}/OpenHarmony.p12" \
        -outFile "${profile_path}/Firefox.p7b" \
        -keyPwd "123456" -keystorePwd "123456"
fi

java -jar "${sign_tool_path}/hap-sign-tool.jar" sign-app \
    -keyAlias "openharmony application release" \
    -signAlg "SHA256withECDSA" -mode "localSign" \
    -appCertFile "${profile_path}/OpenHarmonyApplication.pem" \
    -profileFile "${profile_path}/Firefox.p7b" \
    -inFile "${nosign_hap_path}" \
    -keystoreFile "${sign_tool_path}/OpenHarmony.p12" \
    -outFile "${sign_hap_path}" \
    -keyPwd "123456" -keystorePwd "123456"
