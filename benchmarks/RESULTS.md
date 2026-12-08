# Resultados locais — 14/10/2026

Máquina: AMD Ryzen 9 5900X 12-Core Processor; Linux-6.14.0-1020-oem-x86_64-with-glibc2.39.

Launcher Release compilado com GCC 13.3. Execução pelo NativeLab MCP, sem builds ou testes concorrentes. Host compartilhado, sem isolamento de CPU. Cada cenário teve três aquecimentos e vinte amostras. Os números são observações deste exemplo, não garantias para outros programas.

- GCC: `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`.
- Clang: `clang version 21.0.0git (https://github.com/llvm/llvm-project.git 3bd3e06f3fe418e24af65457877f40cee0544f9d)`.

SHA-256 do launcher: `08f4e9334fb97b683096dcc46097ce03ca489c5a06e60904f8a6bfb3f73341c2`.

## Tempo até o início de main

Tempo medido pelo processo Python desde antes de criar o launcher até receber um marcador emitido no início de `main`. Inclui criação de processo, escalonamento, validação e, quando necessário, compilação. O cenário frio remove somente o cache do launcher, mantendo o page cache do Linux. Fonte: pequeno programa com vector, string e header local, disponível em [benchmark.cpp](benchmark.cpp).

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

## Profilamento do hit do executável — 14/10/2026, 21h BRT

Medições via NativeLab MCP, launcher Release existente, mesmo programa do
benchmark, caches isolados, três aquecimentos e trinta amostras por cenário.
Os tempos abaixo foram medidos sem tracing, com page cache aquecido, sem
isolamento de CPU. “Com PCH” significa que o executável foi originalmente
compilado com PCH: em todos estes hits não há compilação nem carregamento da PCH.

| Executável | Até main mediana / p95 (ms) | Launcher até exec (ms) | Lookup (ms) | Identidade do compilador (ms) |
|---|---:|---:|---:|---:|
| GCC, com PCH | 30,06 / 32,53 | 27,39 | 26,71 | 0,46 |
| GCC, sem PCH | 28,17 / 30,66 | 25,90 | 25,26 | 0,46 |
| Clang, com PCH | 29,50 / 32,97 | 27,07 | 26,45 | 0,41 |
| Clang, sem PCH | 28,00 / 31,48 | 25,64 | 25,00 | 0,42 |

O lookup representa cerca de 97,5% do tempo interno do launcher no caso GCC
com PCH. Seu manifest tem 1.058.855 bytes, 3.750 diretórios e 343 arquivos.
Sem PCH, continuam os mesmos 3.750 diretórios, com 194 arquivos.

O strace desse hit GCC com PCH contabilizou 8.342 chamadas newfstatat,
366 readlink, 144 read, 16 openat e dois flock. newfstatat correspondeu a
90,91% do tempo de syscalls reportado por strace, não do tempo real sem tracing.
Os dois locks levaram aproximadamente 9 microssegundos cada no trace detalhado,
sem evidência de contenção nesta execução sequencial. Não há fsync, rename,
getdents64, criação de subprocesso ou execução de compilador no hit observado.
Os arquivos abertos são bibliotecas do runtime, fonte, dois manifests, locks e
binário. Não há releitura de conteúdo dos headers nem da PCH.

O microbenchmark ligado à biblioteca de produção isolou as operações sobre o
manifest GCC com PCH (30 amostras sem tracing, após três aquecimentos por etapa):

| Operação | Mediana (ms) |
|---|---:|
| Ler e fazer parse do manifest | 0,95 |
| Parse de bytes já em memória | 0,68 |
| Validar manifest completo | 21,54 |
| Validar apenas os diretórios | 19,51 |
| Validar apenas os arquivos | 1,79 |

As etapas isoladas usam cópias e caches aquecidos no mesmo processo: não são uma
decomposição aditiva exata do tempo de uma invocação do launcher. Remover entradas
é apenas uma técnica de diagnóstico, não uma política correta de cache com as
garantias atuais. Callgrind nesse microbenchmark também aponta resolução de
caminhos, fingerprint, alocação de strings e serialização como trabalho relevante
de CPU; suas contagens de instruções não medem tempo de kernel.

O gargalo é a validação dos diretórios de busca em Manifest::valid
(src/dependency.cpp), que faz stat via fingerprint e lstat na resolução de cada
caminho. Isso verifica se apareceram headers que mudariam a resolução dos
includes, mesmo sem alteração dos headers anteriormente utilizados. O tamanho
da árvore de includes instalada influencia o custo até para scripts pequenos.
Não há evidência aqui de que transferir os artefatos do cache para RAM resolveria
o problema: predominam consultas de metadados de dependências externas ao cache.

Existem duas decisões distintas: preservar a invalidação automática e reduzir
consultas duplicadas/serialização, ou mudar o contrato para reutilizar o binário
com base no script/configuração e exigir --rebuild após mudanças externas.
A segunda elimina grande parte deste trabalho, mas deixa de detectar alterações
em headers, bibliotecas e toolchain automaticamente. Nenhuma mudança de política
ou otimização de produção foi aplicada neste profilamento.

Reprodução via NativeLab, a partir da raiz do repositório:

```bash
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --validate-external --output benchmarks/cache-profile-full
g++ -O3 -std=c++23 -Iinclude benchmarks/profile_manifest.cpp build/libcxx_execute_lib.a -o build/profile_manifest
# Use o caminho do manifest bin-* no cache isolado informado por results.json:
build/profile_manifest /caminho/do/cache/cxx_execute/metadata/bin-CHAVE
valgrind --tool=callgrind --callgrind-out-file=/tmp/manifest.callgrind build/profile_manifest /caminho/do/cache/cxx_execute/metadata/bin-CHAVE
```

Dados: [amostras e manifests](cache-profile/results.json),
[etapas isoladas](cache-profile/manifest-phases.csv),
[resumo strace GCC](cache-profile/g++-pch-strace-summary.txt).
Traces completos comprimidos e perfil Callgrind ficam em cache-profile.
O perf instalado não tem o backend correspondente ao kernel. Callgrind direto
no launcher provoca BYPASS por LD_PRELOAD e não serve para medir esse hit;
por isso o perfil de CPU foi obtido com o microbenchmark das rotinas de produção.

## Padrões novos: hit direto e PCH opcional — 14/10/2026, 21h BRT

Após o diagnóstico, o padrão passou a `validate_external_dependencies = false`
e `pch = false`. A validação externa continua disponível na configuração global
ou adjacente. PCH pode ser ativada com `pch = true`, `--pch-default` ou
`--pch HEADER`. Alterações externas exigem `--rebuild` quando a validação está
desabilitada; recompilações continuam validando a PCH que forem reutilizar.

O caminho direto usa um registro de aproximadamente 600 bytes, contendo apenas
o executável publicado, antes de identificar o compilador. O conteúdo do script,
opções efetivas, cwd e ambiente de compilação entram na chave. Permissões,
symlinks e integridade do próprio binário continuam verificadas. O lookup completo
é usado em misses, com `--rebuild` ou quando a validação externa está habilitada.

Comparação sequencial via NativeLab, mesmo launcher Release, três aquecimentos
e trinta amostras por caso, sem testes/builds concorrentes. Tempos até main incluem
criação de processo e escalonamento. Host sem isolamento de CPU; page cache aquecido.

| Executável | Direto: mediana / p95 (ms) | Validação externa: mediana / p95 (ms) | Launcher direto até exec (ms) |
|---|---:|---:|---:|
| g++-pch | 2.01 / 2.31 | 29.19 / 31.23 | 0.228 |
| g++-no-pch | 2.06 / 2.39 | 28.93 / 32.03 | 0.239 |
| clang++-pch | 2.05 / 2.38 | 31.21 / 32.71 | 0.248 |
| clang++-no-pch | 1.98 / 2.25 | 29.18 / 31.03 | 0.224 |

No GCC sem PCH, o lookup direto levou 0,053 ms (mediana). O strace registrou
26 newfstatat e 213 syscalls no total, contra 8.044 newfstatat no perfil original
sem PCH. O teste de tracing verifica que o hit direto não consulta /usr/include,
metadata/compiler-* ou metadata/bin-*. O perfil “com PCH” usa --pch-default
explicitamente; hits não carregam PCH em nenhum modo.

Validação: build Release, testes unitários e 29 testes de integração reais com
GCC/Clang via NativeLab, sem skips; clang-format e git diff --check passaram.
Os testes cobrem invalidação externa opcional, precedência global/local, hit com
compilador removido, --rebuild, PCH desligada por padrão e overrides via CLI/config,
além de corrupção de artefatos, concorrência e coleta de cache.

Dados brutos: [direto](cache-profile-direct/results.json) e
[validação externa](cache-profile-full/results.json). Ambos registram o mesmo
SHA-256 do launcher e preservam summaries e traces comprimidos.

```bash
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --output benchmarks/cache-profile-direct
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --validate-external --output benchmarks/cache-profile-full
```

### Migração do harness para C++

Os números históricos acima foram coletados pelo harness Python original.
Os comandos de reprodução agora usam scripts C++ executados pelo próprio
`cxx_execute`. O novo harness usa `posix_spawnp`, captura diagnósticos em arquivos
privados e mantém o pipe com marcador no início de `main`. Os relatórios novos
identificam esse método no campo `measurement`; a migração não reescreve as
amostras históricas e pode alterar o overhead do processo pai.

# GOAL 1 — correção, otimização e arquitetura — 08/12/2026

Máquina: AMD Ryzen 9 5900X (12C/24T, SHA-NI), 125 GB RAM, btrfs sobre LUKS,
Linux 6.14.0-1020-oem, glibc 2.39. Launchers Release compilados com GCC 14.2.
Compiladores medidos: `g++` (GCC 13.3) e `clang++` 23.1.2. Host compartilhado,
sem isolamento de CPU; por isso as execuções foram **intercaladas** (antes,
depois, antes, depois), 2 rodadas × 10 amostras após 2 aquecimentos, e os
valores abaixo são a média das medianas das rodadas. "Antes" é o commit
b995610; "depois" é o fim do GOAL 1. Dados brutos de uma rodada:
[antes](goal1-before.json), [depois](goal1-after.json).

## Tempo até `main` (ms)

| Cenário | GCC antes | GCC depois | Clang antes | Clang depois |
|---|---:|---:|---:|---:|
| Hit direto (padrão) | 2.01 | 2.04 | 2.00 | 2.05 |
| Hit com validação externa | 26.67 | 7.63 (−71%) | 25.81 | 7.37 (−71%) |
| Descoberta da toolchain (miss) | 626.62 | 328.84 (−48%) | 1784.65 | 398.26 (−78%) |
| Recompilação sem PCH | 346.98 | 279.11 (−20%) | 317.67 | 243.74 (−23%) |
| Construção da PCH | 2730.32 | 2327.74 (−15%) | 1416.06 | 1228.43 (−13%) |
| Primeira execução (fria) | 2993.89 | 2333.72 (−22%) | 2900.95 | 1384.21 (−52%) |

O hit direto foi remedido isoladamente (3 rodadas intercaladas × 40 amostras):
medianas 2.00–2.03 ms antes e depois nos dois compiladores, p95 2.15–2.26 ms;
a diferença da tabela é ruído. Nenhum worker, scanner ou compilador é criado
nesse caminho.

## Etapas (ms, Clang, descoberta)

| Etapa | Antes | Depois |
|---|---:|---:|
| Identidade do compilador | 1472.27 | 155.34 (sondas 52.4, closure 1.2, hash 88.4) |
| Validação + publicação | 96.19 | 22.02 |
| Compilação + link | 212.23 | 215.69 |
| Limpeza do cache | — | 0.33 |

## Decisões medidas

| Decisão | Medição | Resultado |
|---|---|---|
| Hash | picosha2 173 MB/s; SHA-256 portátil 362; SHA-NI 2263; OpenSSL 2278; XXH3-128 23361 | SHA-NI com fallback portátil. XXH3 rejeitado (não resistente a colisões); OpenSSL rejeitado (carregar libcrypto custa no hit direto) |
| stat | 4125 caminhos: stat+lstat 11.35 ms; lstat 5.63; statx igual; fstatat com O_PATH 7.47 | um lstat por caminho com memo de ancestrais |
| Paralelismo da validação | lstat com 1/2/4/8/12/24 threads: 5.63/3.58/1.90/1.05/0.91/0.98 ms; criar+juntar 8 threads 0.18 ms | paralelo acima de 512 registros, blocos de 64 |
| `--jobs` | hit externo 12.9/10.8/8.7/8.5/8.5/8.8 ms e identidade Clang 281/158/156/156/155/155 ms com 1/2/4/8/12/24 | `auto` = min(CPUs, 8) |
| PCH no Clang | `-fpch-validate-input-files-content` na construção e no uso | header tocado sem mudança não força reconstrução |
| Manifest | parse 1.01 → 0.46 ms; validação 21.5 ms (formato 1) → 6.5 ms sequencial / 2.2 ms paralela | formato 2 binário tipado |

PCH e paralelismo não são presumidos vantajosos: a PCH padrão continua mais
lenta que compilar este programa sem PCH, e o hit direto não cria workers.
