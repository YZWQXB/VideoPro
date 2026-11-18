#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""给 Qt Creator 6 的自动套件补一个显示名（它自动生成时没写 DisplayName）"""
import os
import shutil

path = os.path.expanduser("~/.config/QtCreator6/QtProject/qtcreator/profiles.xml")
shutil.copy(path, path + ".bak")

with open(path, encoding="utf-8") as f:
    text = f.read()

start = text.index("<variable>Profile.0</variable>")
end = text.find("<variable>Profile.1</variable>")
if end < 0:
    end = text.find("</qtcreator>")

block = text[start:end]

if "PE.Profile.DisplayName" in block:
    print("已经有名字，跳过")
else:
    anchor = '<value type="QString" key="PE.Profile.Id">'
    pos = block.index(anchor)
    line = '   <value type="QString" key="PE.Profile.DisplayName">Desktop Qt 5.15.3 GCC 64bit</value>\n'
    block = block[:pos] + line + block[pos:]
    text = text[:start] + block + text[end:]
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    print("已写入 DisplayName")

# 顺便确认这个 kit 绑的 Qt
import re
qid = re.search(r'key="QtSupport\.QtInformation">(\d+)', block)
print("kit 绑定的 Qt id =", qid.group(1) if qid else "?")
