# C++ tools (scan, search311). Tests run during the build, so an image only exists if they pass.
FROM ubuntu:24.04 AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ cmake ninja-build \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY include ./include
COPY src ./src
COPY tests ./tests
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
 && cmake --build build \
 && ctest --test-dir build --output-on-failure

FROM ubuntu:24.04 AS scan
RUN useradd --system --no-create-home --shell /usr/sbin/nologin city311
COPY --from=build /src/build/scan /src/build/search311 /usr/local/bin/
USER city311
ENTRYPOINT ["scan"]
