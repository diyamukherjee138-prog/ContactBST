FROM debian:bookworm-slim AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    gcc \
    libc6-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY main.c mongoose.c mongoose.h ./
RUN gcc -O2 main.c mongoose.c -o server -lpthread

FROM debian:bookworm-slim

WORKDIR /app
COPY --from=builder /app/server ./server
COPY index.html ./index.html

ENV PORT=10000
EXPOSE 10000

CMD ["./server"]
