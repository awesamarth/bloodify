# source this: Blood, and one Xcode for its compiler and linker (the SDK of the command line tools is newer than Xcode's linker).
export PATH="$HOME/.blood/bin:$PATH"
if [ "$(uname)" = Linux ]; then
  # A compiler that lets the toolkit name its libraries.
  export BLOOD_CC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/app/bloodify/linux/cc"
else
  export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
  export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
fi
