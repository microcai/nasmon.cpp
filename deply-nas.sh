#!/bin/bash

cd $(dirname $0)

# build
cmake --build build --config Release

# deploy Web to nas
rsync -av www/ nas:/usr/share/webapps/nasmon/
# deploy nasmon to nas
ssh nas rm /usr/bin/nasmon
rsync -av build/Release/nasmon nas:/usr/bin/nasmon

# restart nasmon
ssh nas "systemctl restart nasmon"
ssh nas "systemctl status nasmon"
