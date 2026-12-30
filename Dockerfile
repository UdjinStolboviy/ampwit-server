FROM --platform=$BUILDPLATFORM golang:1.27-alpine AS build
WORKDIR /src
COPY go.mod go.sum ./
RUN go mod download
COPY . .
ARG TARGETOS TARGETARCH TARGETVARIANT
RUN CGO_ENABLED=0 GOOS=$TARGETOS GOARCH=$TARGETARCH GOARM=${TARGETVARIANT#v} go build -trimpath -ldflags="-s -w" -o /ampwit-server . \
 && mkdir -p /empty/data /empty/tmp

FROM scratch
COPY --from=build /ampwit-server /ampwit-server
COPY --from=build --chown=1000:1000 /empty/data /data
COPY --from=build --chown=1000:1000 /empty/tmp /tmp
COPY LICENSE NOTICE DISCLAIMER.md LICENSES-GO.txt codecs/LICENSES.md /licenses/
COPY codecs/licenses /licenses/codecs
USER 1000:1000
ENV AMPWIT_DATA=/data AMPWIT_NAME=Ampwit
VOLUME /data
EXPOSE 8484
ENTRYPOINT ["/ampwit-server"]
