# HFT Middleware Architecture

中文深色手册第三版，包含 28 章、4 个附录和 11 张矢量图。

- [阅读 PDF](HFT_Middleware_Architecture_CN_Dark.pdf)
- [维护用 Markdown 源稿](HFT_Middleware_Architecture_CN.md)
- [C++20 OA 参考程序](HFT_Middleware_OA_Reference.cpp)
- [Active-passive 与 Aeron Cluster 专题](active_passive_vs_aeron_cluster.md)

## 本版变更

将原 117 页主体与后续追加专题整合，统一章节、目录、书签和页码。各章补充不变量、具体机制、故障窗口、算例和验证方法；新增通信 framework/registry/订阅生命周期、LP Last Look 与成交恢复、Kafka/Archive/Cluster 横向选型及排查。

重点区分 transport acceptance、recording、durability、consensus commit、业务结果和外部执行。修复原补充页部分字符与断行问题。C++ 参考程序保留现有实现，PDF 代码附录与该源文件一致。

## 构建

需要 Python 3.10+、WeasyPrint 系统依赖，以及 Noto Sans CJK SC、DejaVu Sans Mono 字体。字体或排版引擎不同可能改变分页。

```bash
python3 -m venv .venv-pdf
.venv-pdf/bin/pip install -r requirements-pdf.txt
.venv-pdf/bin/python build_middleware_pdf.py
```

可选 `--output /path/to/report.pdf` 和 `--html-output /path/to/preview.html`。默认覆盖本目录中的 PDF。目录页码和 PDF 书签自动生成；源稿内 `[FIGURE:name]` 标记由构建脚本生成对应 SVG，引用编号由附录 B 的资料表解析。

基础 OA 验证：

```bash
g++ -std=c++20 -O2 -Wall -Wextra -Werror -pthread \
  HFT_Middleware_OA_Reference.cpp -o /tmp/hft_middleware_oa
/tmp/hft_middleware_oa
```

本次执行上述基础断言并检查生成 PDF 的中文、表格、链接、书签和页面边界。未执行生产网络、持久化、HA 或延迟实验，也未编译/链接正文 gRPC 示例。算例和架构候选不代表实测或生产审计。
