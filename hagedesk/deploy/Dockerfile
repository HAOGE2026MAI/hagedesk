FROM golang:1.26-alpine AS builder
WORKDIR /src
COPY go.mod go.sum ./
RUN go mod download
COPY . .
RUN CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -trimpath -ldflags="-s -w" -o /out/hagedesk-hub ./cmd/hagedesk-server

FROM alpine:3.21
RUN apk add --no-cache ca-certificates tzdata && adduser -D -u 10001 hagedesk
WORKDIR /app
COPY --from=builder /out/hagedesk-hub /app/hagedesk-hub
RUN mkdir -p /data && chown hagedesk:hagedesk /data
USER hagedesk
VOLUME ["/data"]
EXPOSE 9443
ENTRYPOINT ["/app/hagedesk-hub"]
