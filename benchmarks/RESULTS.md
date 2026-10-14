# Resultados locais — 14/10/2026

Máquina: AMD Ryzen 9 5900X 12-Core Processor; Linux-6.14.0-1020-oem-x86_64-with-glibc2.39.

Launcher Release compilado com GCC 13.3. Execução pelo NativeLab MCP, sem builds ou testes concorrentes. Host compartilhado, sem isolamento de CPU. Cada cenário teve três aquecimentos e vinte amostras. Os números são observações deste exemplo, não garantias para outros programas.

- GCC: `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`.
- Clang: `clang version 21.0.0git (https://github.com/llvm/llvm-project.git 3bd3e06f3fe418e24af65457877f40cee0544f9d)`.

SHA-256 do launcher: `08f4e9334fb97b683096dcc46097ce03ca489c5a06e60904f8a6bfb3f73341c2`.

## Tempo até o início de main

Tempo medido pelo processo Python desde antes de criar o launcher até receber um marcador emitido no início de `main`. Inclui criação de processo, escalonamento, validação e, quando necessário, compilação. O cenário frio remove somente o cache do launcher, mantendo o page cache do Linux. Fonte: pequeno programa com vector, string e header local, disponível em [benchmark.py](benchmark.py).

| Cenário | GCC mediana / p95 (ms) | Clang mediana / p95 (ms) |
|---|---:|---:|
| Cache hit | 29.76 / 30.92 | 29.59 / 30.72 |
| Primeira execução completa | 3960.47 / 4200.00 | 4109.63 / 4211.72 |
| Recompilação sem PCH | 567.75 / 581.29 | 688.29 / 698.89 |
| Recompilação com PCH preparada | 615.14 / 635.60 | 825.71 / 847.99 |
| Alteração do script | 627.17 / 647.46 | 819.44 / 835.59 |
| Alteração de header local | 637.93 / 664.55 | 869.40 / 921.06 |

Inicialização mínima (`--version`, incluindo criação do processo): mediana 1.09 ms; p95 1.25 ms.

## Comparação de flags

Cada perfil altera apenas a opção indicada sobre o padrão `-std=c++23 -O0`. `-O2` substitui a otimização efetiva; `-pipe` e `lld` mantêm `-O0`. As compilações são forçadas, preservando a PCH preparada quando aplicável. Valores em ms, mediana / p95.

| Compilador | Perfil | Sem PCH | PCH preparada |
|---|---|---:|---:|
| GCC | base | 567.75 / 581.29 | 615.14 / 635.60 |
| GCC | O2 | 588.68 / 601.50 | 634.28 / 644.13 |
| GCC | pipe | 556.11 / 571.48 | 619.08 / 633.91 |
| GCC | lld | 543.07 / 556.63 | 599.13 / 619.34 |
| Clang | base | 688.29 / 698.89 | 825.71 / 847.99 |
| Clang | O2 | 708.89 / 728.81 | 859.12 / 881.73 |
| Clang | pipe | 677.44 / 695.88 | 826.31 / 845.21 |
| Clang | lld | 670.58 / 689.56 | 813.27 / 840.93 |

## Etapas e tamanhos

Valores do cenário de primeira execução. Compilação e link são medidos juntos. A soma das medianas das etapas não precisa coincidir com a mediana total; a captura de diretórios e outros custos de coordenação também fazem parte do total. Tamanhos são os observados após a última amostra fria.

| Compilador | Gerar PCH (ms) | Compilar + link (ms) | PCH (MiB) | Binário (KiB) | Cache (MiB) |
|---|---:|---:|---:|---:|---:|
| GCC | 3064.71 | 327.01 | 89.98 | 40.09 | 92.04 |
| Clang | 1860.93 | 468.09 | 17.24 | 36.31 | 19.31 |

## Interpretação e reprodução

O cache do executável evita iniciar o compilador e reduz substancialmente o tempo até `main`. A validação conservadora de arquivos e diretórios ainda domina o custo do cache hit. A PCH padrão ampla foi mais lenta que compilar este programa pequeno sem PCH, em ambos os compiladores. Para esse tipo de programa, `--no-pch` é uma opção útil; uma PCH personalizada deve ser avaliada com os headers reais da aplicação. Nenhuma flag deve ser considerada universalmente mais rápida a partir desta amostra.

Os comandos de reprodução estão no [README](../README.md#métricas-testes-e-benchmarks). Dados brutos, etapas, comandos, versões e tamanhos: [baseline](results.json) e [flags](flags-results.json). Cada JSON identifica o executável medido pelo mesmo SHA-256.
