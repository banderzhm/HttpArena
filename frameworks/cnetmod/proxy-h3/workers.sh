#!/bin/sh
# Match the HTTP/3 edge worker count to the container's CPU set. nginx's
# "auto" mode can see host CPUs that are unavailable to this container.
sed -i "s/^worker_processes .*/worker_processes $(nproc);/" /etc/nginx/nginx.conf
