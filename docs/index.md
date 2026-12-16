# CppTradeLocker (preview)

C++17 SDK for the MetaRPC TradeLocker API. It reads accounts, streams prices and trades over gRPC, so you run no trading terminal.

!!! warning "Demo accounts only for now"
    The production service currently accepts TradeLocker demo accounts, not live ones.

!!! note "Preview"
    The method names of this SDK may still change. Test with a demo account before you rely on it.

!!! warning "It costs money while connected"
    An open connection is billed until you call `disconnect`. The first hour is the minimum. Closing your program does not stop it.

The endpoint is `tl.mrpc.pro:443` (gRPC over TLS).

## Estimate the cost of a TradeLocker demo connection

[Open the terminal cost calculator](https://mrpc.pro/tools/terminal-cost?lang=en&utm_source=github&utm_medium=referral&utm_campaign=sdk_docs_cost&utm_content=cpptradelocker_en&platform=tl) and select **cTrader / TradeLocker**. For one short paid test, enter **1 terminal**, **0 copiers**, **1 day** and **1 hour**. Use the full first hour even if you disconnect after ten minutes. The calculator does not connect to your account.

<details>
<summary>Cost calculator in 16 languages</summary>
<p>
<a lang="en" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=en&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_en&amp;platform=tl">English</a> ·
<a lang="es" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=es&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_es&amp;platform=tl">Español</a> ·
<a lang="pt" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=pt&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_pt&amp;platform=tl">Português</a> ·
<a lang="fr" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=fr&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_fr&amp;platform=tl">Français</a> ·
<a lang="ru" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=ru&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_ru&amp;platform=tl">Русский</a> ·
<a lang="zh" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=zh&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_zh&amp;platform=tl">中文</a> ·
<a lang="ja" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=ja&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_ja&amp;platform=tl">日本語</a> ·
<a lang="ko" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=ko&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_ko&amp;platform=tl">한국어</a> ·
<a lang="vi" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=vi&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_vi&amp;platform=tl">Tiếng Việt</a> ·
<a lang="id" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=id&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_id&amp;platform=tl">Bahasa Indonesia</a> ·
<a lang="th" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=th&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_th&amp;platform=tl">ไทย</a> ·
<a lang="tr" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=tr&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_tr&amp;platform=tl">Türkçe</a> ·
<a lang="ar" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=ar&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_ar&amp;platform=tl">العربية</a> ·
<a lang="hi" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=hi&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_hi&amp;platform=tl">हिन्दी</a> ·
<a lang="bn" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=bn&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_bn&amp;platform=tl">বাংলা</a> ·
<a lang="ur" dir="auto" href="https://mrpc.pro/tools/terminal-cost?lang=ur&amp;utm_source=github&amp;utm_medium=referral&amp;utm_campaign=sdk_docs_cost&amp;utm_content=cpptradelocker_ur&amp;platform=tl">اردو</a>
</p>
</details>

| Page | What you find there |
| :-- | :-- |
| [Getting started](getting_started.md) | build, sign in, first read |
| [TradeLockerAccount](account.md) | one method per API call |
| [TradeLockerService](service.md) | decimals, symbol names, waiting for results |
| [TradeLockerSugar](sugar.md) | one-line trading |
| [Trading safely](trading_safety.md) | what to do when an answer is lost |
| [Streaming](streaming.md) | live prices, positions and account figures |
| [Errors](errors.md) | `ApiException` and its codes |
