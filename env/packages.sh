# Sourced by both the apt identity stage and the installation stage.
set -- build-essential \
    "clang-$LLVM_VERSION" "llvm-$LLVM_VERSION" "llvm-$LLVM_VERSION-dev" "lld-$LLVM_VERSION" \
    "libclang-$LLVM_VERSION-dev" "libclang-cpp$LLVM_VERSION-dev" "libclang-rt-$LLVM_VERSION-dev" \
    "libclc-$LLVM_VERSION" libzstd-dev zlib1g-dev meson ninja-build cmake ccache \
    python3 python3-pyelftools python3-mako python3-yaml python3-packaging \
    pkgconf git wget unzip zip patch file socat bsdextrautils \
    autoconf automake libtool gettext gperf bison flex \
    glslang-tools spirv-tools spirv-tools-dev spirv-tools-headers \
    mesa-vulkan-drivers libvulkan1 libvulkan-dev
