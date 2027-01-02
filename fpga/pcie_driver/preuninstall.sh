#!/bin/bash
# Taken from https://schneide.blog/2015/08/10/packaging-kernel-modulesdrivers-using-dkms/

VERSION=1.1.0-rc.1

/usr/sbin/dkms remove -m jfjoch -v ${VERSION} --all

exit 0
