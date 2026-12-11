#!/bin/bash -ex

export NDK_CCACHE=$(which ccache)

if [ ! -z "${ANDROID_KEYSTORE_B64}" ]; then
    export ANDROID_KEYSTORE_FILE="${GITHUB_WORKSPACE}/ks.jks"
    decoded="${GITHUB_WORKSPACE}/ks-decoded"
    base64 --decode <<< "${ANDROID_KEYSTORE_B64}" > "${decoded}"
    # The secret may hold either a JKS or a PKCS#12 keystore; Gradle is always handed a JKS. The
    # trace is turned off here so that the password does not end up in the published build log.
    keytool="${JAVA_HOME:+${JAVA_HOME}/bin/}keytool"
    set +x
    if ! "${keytool}" -importkeystore -noprompt \
            -srckeystore "${decoded}" -srcstoretype PKCS12 \
            -srcstorepass "${ANDROID_KEYSTORE_PASS}" \
            -destkeystore "${ANDROID_KEYSTORE_FILE}" -deststoretype JKS \
            -deststorepass "${ANDROID_KEYSTORE_PASS}"; then
        echo "The keystore is not PKCS#12, using it as it is"
        cp "${decoded}" "${ANDROID_KEYSTORE_FILE}"
    fi
    set -x
    rm -f "${decoded}"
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
