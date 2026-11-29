FROM gcc:13.3.0-bookworm@sha256:1d71f0f3450214bef38fe09e6f610fb6cca90cf97b43f4ce845bfc32a4168818 AS build
WORKDIR /src
COPY vendor/ vendor/
COPY src/ src/
RUN g++ -std=c++20 -O3 -ffp-contract=off -Wall -Wextra -Wpedantic -static -s -Ivendor src/main.cpp -o /minivectordb

FROM scratch
COPY --from=build /minivectordb /minivectordb
VOLUME ["/data"]
ENTRYPOINT ["/minivectordb"]
CMD ["--data-dir", "/data"]
