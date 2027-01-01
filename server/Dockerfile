# Build stage. CI pins its actions by digest; pin this tag by digest too in a
# reproducible-build pipeline (P2-9). The version must satisfy server/go.mod.
FROM golang:1.26-alpine@sha256:4d2cf55d41880773be5cf6ad35fbdd53d3555d44e476a7892594482eac973bbe AS build
WORKDIR /src
COPY go.mod go.sum ./
RUN go mod download
COPY . .
RUN CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o /out/rincast-server .

# P2-9: run as the distroless nonroot user (UID 65532) instead of root, so the
# signing key and bbolt database in /data are not root-owned and a container
# escape does not start as root.
FROM gcr.io/distroless/static-debian12:nonroot@sha256:afa5c872c891853ca7fcf1f12c3edb23f7eeef36189728842dd51042ff57f7ab
COPY --from=build /out/rincast-server /rincast-server
VOLUME /data
EXPOSE 8080/tcp 38720/udp
ENV RINCAST_DATA=/data
# Distroless has no shell or curl, so the healthcheck uses the binary's own
# -healthcheck probe against the loopback /api/v1/health (P2-9).
HEALTHCHECK --interval=30s --timeout=3s --start-period=10s --retries=3 \
	CMD ["/rincast-server", "-healthcheck"]
USER nonroot
ENTRYPOINT ["/rincast-server"]
