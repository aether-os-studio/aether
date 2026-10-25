#!/bin/sh
# Serve a static page and measure the request latency a client sees.
mkdir -p /var/log/nginx /run
cat > /etc/nginx/bench.conf <<'EOF'
worker_processes 1;
error_log /var/log/nginx/error.log;
pid /run/nginx.pid;
events {
    worker_connections 1024;
}
http {
    access_log off;
    default_type text/plain;
    server {
        listen 8080;
        root /usr/share/nginx/html;
        index index.html;
        location / {
            root /usr/share/nginx/html;
            autoindex on;
            autoindex_exact_size off;
            autoindex_localtime on;
        }
    }
}
EOF
dd if=/dev/zero of=/usr/share/nginx/html/test.bin bs=1k count=4
/usr/bin/nginx -c /etc/nginx/bench.conf || {
    echo 'nginx-bench: failed'
    exit 1
}
waited=0
while [ ! -f /run/nginx.pid ] && [ "$waited" -lt 100 ]; do
    sleep 0.05
    waited=$((waited + 1))
done
for spec in '1 200' '10 500' '50 1000' '100 1000' '1000 1000'; do
    set -- $spec
    echo "nginx-bench: concurrency $1 requests $2"
    /usr/bin/ab -c "$1" -n "$2" -k http://127.0.0.1:8080/index.html
done
/usr/bin/ab -c 32 -n 200000 -k http://127.0.0.1:8080/test.bin
/usr/bin/nginx -c /etc/nginx/bench.conf -s stop
echo 'nginx-bench: done'
