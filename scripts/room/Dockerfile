FROM ubuntu:24.04 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends build-essential cmake ninja-build pkg-config git ca-certificates libssl-dev gamemode-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY source.tar.gz /tmp/source.tar.gz
RUN tar -xzf /tmp/source.tar.gz -C /src && rm /tmp/source.tar.gz
COPY pre-commit /src/hooks/pre-commit
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_QT=OFF -DENABLE_SDL2=OFF -DENABLE_SDL2_FRONTEND=OFF \
    -DENABLE_TESTS=OFF -DENABLE_DEDICATED_ROOM=ON -DENABLE_WEB_SERVICE=OFF \
    -DENABLE_SCRIPTING=OFF -DENABLE_CUBEB=OFF -DENABLE_OPENAL=OFF \
    -DENABLE_LIBUSB=OFF -DENABLE_OPENGL=OFF -DENABLE_VULKAN=OFF \
    -DENABLE_LTO=OFF -DLIME3DS_USE_PRECOMPILED_HEADERS=OFF \
    -DLIME3DS_WARNINGS_AS_ERRORS=OFF -DUSE_SYSTEM_OPENSSL=ON
RUN cmake --build /build --target lime-room --parallel 4 && strip /build/bin/Release/lime3ds-room && ldd /build/bin/Release/lime3ds-room

FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive HOME=/data XDG_DATA_HOME=/data XDG_CONFIG_HOME=/data
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates libstdc++6 libgcc-s1 libgamemode0 libssl3t64 && rm -rf /var/lib/apt/lists/*
COPY --from=build /build/bin/Release/lime3ds-room /usr/local/bin/limomada-room
USER 10001:10001
WORKDIR /data
EXPOSE 24872/udp
ENTRYPOINT ["/usr/local/bin/limomada-room"]
