#!/bin/sh
# Match the nginx worker count to the container's CPU set.
sed -i "s/^worker_processes .*/worker_processes $(nproc);/" /etc/nginx/nginx.conf
