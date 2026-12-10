#!/bin/bash -ex

export NDK_CCACHE=$(which ccache)

if [ ! -z "${ANDROID_KEYSTORE_B64}" ]; then
    export ANDROID_KEYSTORE_FILE="${GITHUB_WORKSPACE}/ks.jks"
    base64 --decode <<< "${ANDROID_KEYSTORE_B64}" > "${ANDROID_KEYSTORE_FILE}"
fi

cd src/android
chmod +x ./gradlew

if [[ "$TARGET" == "googleplay" ]]; then
    ./gradlew assembleGooglePlayRelease
    ./gradlew bundleGooglePlayRelease
else
    # vanilla is the RF package name, rfplus has an application id of its own so that it can be
    # installed next to it; both are published.
    ./gradlew assembleVanillaRelease assembleRfplusRelease
    ./gradlew bundleVanillaRelease
fi

ccache -s -v

if [ ! -z "${ANDROID_KEYSTORE_B64}" ]; then
    rm "${ANDROID_KEYSTORE_FILE}"
fi
