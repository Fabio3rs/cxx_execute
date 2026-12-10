# cxx_execute

Execute arquivos C++ como scripts no Linux, com GCC ou Clang, descoberta de
módulos e dependências, compilação incremental e cache persistente de código
nativo. A ideia é experimentar uma ergonomia de scripting semelhante à de
Python, preservando a linguagem e a toolchain C++.

> [!WARNING]
> **CÓDIGO ABSOLUTAMENTE EXPERIMENTAL, INICIALMENTE FOCADO EM USO PRÓPRIO E DE ESTUDO.**
>
> Este é um projeto pessoal de pesquisa e prototipagem, em estágio inicial.
> A CLI, os formatos de configuração, os contratos de cache e a implementação
> podem mudar sem aviso. Podem existir bugs, incompatibilidades e resultados
> incorretos de compilação, descoberta ou invalidação de artefatos, mesmo com
> os testes atuais passando. Não utilize em produção, sistemas críticos ou
> operações sobre dados importantes. Não há garantia de estabilidade,
> compatibilidade, segurança ou suporte.
>
> **Não é uma sandbox.** Scripts, bibliotecas, ferramentas de compilação e
> configurações CMake executam com as permissões do usuário. Use somente código
> e projetos confiáveis; não execute como root.

Este projeto foi desenvolvido com a assistência de agentes LLM de programação
(Claude e Codex).

## Motivação e capacidades

O launcher usa o compilador instalado para construir um executável nativo e
substitui seu próprio processo pelo programa compilado. Não há daemon,
interpretador, shell de compilação ou runtime próprio.

- Shebang em arquivos `.cpp`, com argumentos, stdin, stdout e código de saída.
- Headers tradicionais e named modules C++20+, com descoberta automática de
  interfaces locais, módulos instalados e dependências transitivas.
- Resolução de flags e bibliotecas por `pkg-config`, quando há metadados adequados.
- PCH opcional, cache de executáveis, objetos e interfaces de módulos
  (BMI/CMI) e builds paralelos com múltiplas unidades de tradução.
- Scripts independentes podem compartilhar uma pasta sem que seus `.cpp`
  vizinhos sejam compilados automaticamente.
- `cxx_make_module`: gerador experimental de fachadas modulares a partir de
  bibliotecas existentes, usando Clang AST e PCH seletiva.
- Diagnósticos, métricas, benchmarks e testes de integração reproduzíveis.

A execução ordinária não baixa, instala nem gera bibliotecas implicitamente.
O suporte a Conan e a integração do gerador ao CLI principal são trabalhos
futuros, não funcionalidades disponíveis nesta revisão.

## Compilar, testar e instalar

Requisitos do launcher: Linux, compilador C++23, CMake 3.20+ e um gerador de
build (por exemplo, Ninja ou Make). `pkg-config`/`pkgconf` é necessário para
usar a resolução baseada em pacotes. Para módulos, use GCC 14+ ou Clang com
`clang-scan-deps` da mesma versão; `import std` requer Clang e uma libc++ com
os fontes dos módulos e o manifesto correspondente. O gerador de fachadas
necessita de Clang, mesmo quando os scripts são compilados com GCC. O Clang
23.1.2 com libc++ usado nos testes e experimentos foi instalado com o
[llvmup](https://github.com/Fabio3rs/llvmup).

```bash
git clone https://github.com/Fabio3rs/cxx_execute.git
cd cxx_execute
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
export PATH="$PWD/build:$PATH"
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
```

Para escolher o compilador do **launcher**, use
`-DCMAKE_CXX_COMPILER=g++` ou `clang++` em um diretório de build separado. O
compilador dos **scripts** é escolhido em tempo de execução. Use
`-DENABLE_TESTS=OFF` para desativar os testes e
`-DENABLE_SANITIZERS=ON` para instrumentar o launcher durante desenvolvimento.

O build do launcher não baixa dependências nem precisa de bibliotecas
criptográficas externas; o SHA-256 próprio tem seleção de SHA-NI em tempo de
execução e fallback portátil. A maioria dos testes de integração e benchmarks
são scripts C++ executados pelo próprio `cxx_execute`. Alguns testes opcionais
com bibliotecas externas e o benchmark de AST/PCH usam Python. Testes e
benchmarks usam o PicoSHA2 incorporado em `third_party/picosha2`, com revisão e
licença próprias.

## Exemplos rápidos

### 1. Um script C++ convencional

Salve como `hello.cpp`:

```cpp
#!/usr/bin/env -S cxx_execute
#include <iostream>

int main(int argc, char** argv) {
    std::cout << "Hello from C++!\n";
    for (int i = 1; i < argc; ++i)
        std::cout << "arg: " << argv[i] << '\n';
}
```

```bash
chmod +x hello.cpp
./hello.cpp foo bar
cxx_execute hello.cpp foo bar
```

### 2. Um módulo local, sem build system adicional

Crie `arithmetic.cppm` na mesma pasta do script:

```cpp
export module arithmetic;

export constexpr int multiply(int a, int b) {
    return a * b;
}
```

Salve `multiply.cpp`:

```cpp
#!/usr/bin/env -S cxx_execute
#include <iostream>
import arithmetic;

int main() {
    std::cout << multiply(6, 7) << '\n';
}
```

```bash
chmod +x multiply.cpp
./multiply.cpp  # 42, com uma toolchain compatível com módulos
./multiply.cpp  # reutiliza o binário em cache quando válido
```

O provedor `arithmetic.cppm` é encontrado pelo nome do módulo. Não é
necessário informar `--modules` ou `--source` para este exemplo.

### 3. A biblioteca padrão como módulo: `import std;`

Salve `std_hello.cpp`:

```cpp
#!/usr/bin/env -S cxx_execute
import std;

int main() {
    std::println("Hello from C++ modules!");
}
```

Com Clang, o scanner correspondente e uma libc++ que forneça `std.cppm`,
configure o script uma vez. Arquivo adjacente `std_hello.cpp.cxx.conf`:

```toml
compiler = "clang++"
standard = "c++23"
cxxflags = ["-stdlib=libc++"]
ldflags = ["-stdlib=libc++"]
```

```bash
chmod +x std_hello.cpp
./std_hello.cpp
```

Use o caminho do Clang que efetivamente encontra o manifesto da libc++ e
suporta `<print>` (por exemplo, uma toolchain instalada com o
[llvmup](https://github.com/Fabio3rs/llvmup) e colocada no `PATH`). A ferramenta não troca o compilador nem a biblioteca
padrão automaticamente. As BMIs da biblioteca padrão podem ser reutilizadas
entre scripts compatíveis. `import std` no GCC 14 não é suportado nesta versão.

### 4. Importar uma biblioteca instalada: cpprequests

O [cpprequests](https://github.com/Fabio3rs/cpprequests) oferece o módulo
`cpprequests` quando construído com `CPPREQUESTS_BUILD_MODULES=ON`. Instale
uma variante compatível com a toolchain escolhida e garanta que o seu
`cpprequests.pc` seja encontrado pelo `pkg-config` (use `PKG_CONFIG_PATH`
para prefixos não padrão).

Salve `http_get.cpp`:

```cpp
#!/usr/bin/env -S cxx_execute
#include <iostream>
import cpprequests;

int main() {
    HttpRequest client;
    auto response = client.request(HttpMethod::GET, "https://httpbin.org/get");
    std::cout << response.text << '\n';
}
```

```bash
cxx_execute modules find cpprequests
chmod +x http_get.cpp
./http_get.cpp
```

Este exemplo faz uma requisição externa. Prefira Clang para a variante com
nlohmann/json, pois há limitações conhecidas no GCC 14. Bibliotecas C++
compiladas contra libc++ e libstdc++ não são intercambiáveis: ao combinar
`import std` com pacotes C++, use versões construídas para a mesma ABI.

### 5. Gerar um módulo para uma biblioteca que não o oferece: xlnt

Com [xlnt](https://github.com/xlnt-community/xlnt) já instalado em um prefixo
compatível, por exemplo `/opt/xlnt`:

```bash
cxx_make_module /opt/xlnt --compiler=clang++ --std=c++23 --publish
cxx_execute modules find xlnt
```

Ou, a partir de um checkout confiável do xlnt com submódulos inicializados,
construa e instale explicitamente em um prefixo privado:

```bash
cxx_make_module ./xlnt --build-install --build-compiler=clang++ \
    --compiler=clang++ --std=c++23 \
    --cmake-arg=-DXLNT_CXX_LANG=23 --cmake-arg=-DSTATIC=ON \
    --cmake-arg=-DTESTS=OFF --publish
```

Salve `sheet.cpp`:

```cpp
#!/usr/bin/env -S cxx_execute
import xlnt;

int main() {
    xlnt::workbook wb;
    auto ws = wb.active_sheet();
    ws.cell("A1").value("C++ modules");
    ws.cell("A2").value(42);
    wb.save("example.xlsx");
}
```

```bash
cxx_execute --compiler clang++ sheet.cpp
```

Com a mesma toolchain escolhida na configuração, também funciona com
`chmod +x sheet.cpp; ./sheet.cpp`. O exemplo cria ou sobrescreve `example.xlsx`
no diretório atual; use uma pasta de testes. A fachada publicada fica no
registro persistente. Os artefatos compilados ficam no cache, separados do
registro. Para avaliar a geração sem a otimização da AST, use
`--ast-pch=off`; `--ast-pch=verify` compara as fachadas quando a otimização
é aplicável.

### 6. Diagnosticar a descoberta e o cache

```bash
cxx_execute modules paths
cxx_execute modules capabilities
cxx_execute modules find xlnt
cxx_execute modules list
cxx_execute --verbose --timings --metrics multiply.cpp
cxx_execute --cache=strict multiply.cpp
cxx_execute cache stats
```

Por padrão, o modo `source` reutiliza o binário conforme o contrato descrito
na seção de cache: alterações em pacotes instalados podem exigir `--rebuild`
ou `--cache=strict`. Os números de desempenho dependem da máquina e da
ferramenta selecionada. Consulte os [benchmarks](benchmarks/RESULTS.md) e a
[documentação de descoberta de módulos](docs/module-discovery.md) antes de
interpretar os resultados experimentais.

O restante deste README é o manual técnico. O modo C++23 não garante que a
biblioteca padrão tenha todas as funcionalidades; o agregador PCH padrão só
inclui `<print>` e `<format>` quando disponíveis. Não há implementação
substituta.

## CLI e argumentos

```bash
cxx_execute --compiler clang++ --verbose --timings hello.cpp
cxx_execute --no-pch hello.cpp
cxx_execute --pch-default hello.cpp
cxx_execute --pch prefix.hpp hello.cpp
cxx_execute --rebuild hello.cpp
cxx_execute --rebuild-pch hello.cpp
cxx_execute --cxxflag=-O2 --cxxflag=-Wall --ldflag=-fuse-ld=lld --lib=-lm -- hello.cpp arg1
cxx_execute --auto-link net.cpp                 # vincula os pacotes dos headers
cxx_execute --source util.cpp --modules main.cpp
cxx_execute cache stats
cxx_execute cache clean
cxx_execute cache clean-workspace [DIR]
cxx_execute --dump-config=effective --script hello.cpp  # configuração efetiva
cxx_execute --save-config --cxxflag=-Wall         # grava em ./.cxx.conf
cxx_execute --edit-config=global                  # abre no $VISUAL/$EDITOR
```

`--cppflag`, `--cxxflag`, `--ldflag` e `--lib` recebem **um argumento** cada e
podem ser repetidos. Opções de dois argumentos podem usar duas ocorrências,
por exemplo `--cppflag=-include --cppflag='header com espaços.hpp'`.

Tudo após o caminho do script pertence ao programa, inclusive `--help` e
`--version`. `--` encerra as opções do launcher; use-o para arquivos começando
com hífen ou chamados `cache`. `argv[0]` mantém a grafia fornecida para o script.
O código de saída e os sinais do programa são os do próprio executável.
Erros do launcher usam 2; erros de compilação preservam o status do compilador;
compilador ausente usa 127 e falha ao executar o binário usa 126.

O shebang requer `/usr/bin/env` com suporte a `-S` e está sujeito ao limite de
comprimento do kernel. Prefira um shebang curto e a configuração adjacente.
Arquivos sem shebang também funcionam.

## Configuração e flags

Três camadas de arquivos, cada uma sobre a anterior, todas opcionais:

| Camada | Arquivo | Alcance |
| --- | --- | --- |
| `global` | `$XDG_CONFIG_HOME/cxx_execute/config.conf` (fallback `~/.config/cxx_execute/config.conf`) | todos os scripts |
| `local` | `.cxx.conf` no diretório do script | os scripts desse diretório |
| `script` | `hello.cpp.cxx.conf` ao lado de `hello.cpp` | só esse script |

Depois delas vêm o ambiente e, por último, a CLI. A camada local é procurada
só no diretório do próprio script (nas operações de configuração e nos
comandos `modules` sem `--script`, no diretório atual): não há busca em diretórios ancestrais nem em
subdiretórios. `sources` só é aceito na camada do script; `workspace`, nas
camadas local e do script; `cache_size_mb`, só na global. Caminhos relativos
(`pch_header`, `workspace`, `module_paths`, `sources`) são relativos ao
arquivo que os contém.

```text
compiler = "g++"
standard = "c++23"
optimization = "0"
pch = false
cache = "source"
cache_size_mb = 2048
cppflags = []
cxxflags = ["-pipe"]
ldflags = []
ldlibs = []
# pch_header = "prefix.hpp"
```

O formato é próprio, pequeno e estrito; **não é um parser TOML**. Aceita strings
entre aspas, arrays de strings em uma linha, booleanos e inteiros. Comentários
começam com `#` fora de strings. Aspas duplas permitem `\n`, `\r`, `\t`, `\\`
e `\"`; aspas simples são literais. Chaves desconhecidas, repetidas e valores
inválidos são erros com arquivo e linha. `cache_size_mb` é global, em MiB.

Precedência do compilador: `--compiler` → `CXX` → configuração do script →
local → global → primeiro disponível entre `c++`, `g++` e `clang++`.

Flags são concatenadas: padrões (`-std=c++23 -O0`) → global → local → script →
ambiente → CLI. Em cada configuração, `cppflags` precede `cxxflags`. A ordem das
ocorrências de CLI é preservada entre flags de pré-processamento e compilação.
As regras de conflitos continuam sendo as do compilador; não há deduplicação.
`standard` e `optimization` selecionam os padrões iniciais; opções `-std` e `-O`
nas listas de flags, no ambiente ou na CLI são posteriores a esses padrões.

A reutilização do executável é escolhida com `--cache=MODO` ou com a chave
`cache = "MODO"` (em qualquer camada; a CLI prevalece sobre a configuração do
script, que prevalece sobre a local, que prevalece sobre a global):

| Modo | Reutiliza quando | Verifica no hit |
| --- | --- | --- |
| `off` | nunca: compila a cada execução, sem publicar o binário | — |
| `exists` | existe o último binário construído ou usado para este caminho de script e estas opções | só o binário; **o fonte não é lido** |
| `source` (padrão) | o conteúdo do script e as opções são os mesmos | só o binário |
| `strict` | além disso, headers, bibliotecas e toolchain não mudaram | todas as dependências observadas |

Em `source` e `exists`, alterações em headers, bibliotecas ou no compilador não
são vistas: use `--rebuild` (ou `--rebuild-pch` para regenerar também a PCH),
ou o modo `strict`. `exists` também ignora edições do próprio script; serve para
execuções repetidas de um script estável. Sem binário válido, comporta-se como
`source`. `strict` valida as dependências a cada execução e custa mais (≈7 ms
contra ≈2 ms por hit nas medições deste projeto). A antiga chave
`validate_external_dependencies = true|false` equivale a `cache = "strict"` ou
`"source"`. Mudanças nas flags, na seleção de compilador/PCH, no cwd e no
ambiente relevante à compilação alteram a chave em todos os modos. Argumentos
do programa não alteram essa chave. Cada artefato intermediário (objeto,
interface de módulo) guarda o nível de validação com que foi registrado: um
artefato de `source`, sem as consultas de include observadas, nunca é
reutilizado por `strict`, que o reconstrói; um de `strict` serve aos dois
modos.

| Variável | Uso |
| --- | --- |
| `CXX` | Executável e argumentos adicionais; `--compiler` substitui ambos |
| `CPPFLAGS` | Pré-processamento, aplicado ao fonte e à PCH |
| `CXXFLAGS` | Compilação, aplicado ao fonte e à PCH |
| `LDFLAGS` | Opções de link, após o fonte |
| `LDLIBS` | Bibliotecas, após as opções de link |

Valores de ambiente aceitam palavras separadas por espaços, aspas simples ou
duplas e escapes com barra invertida fora de aspas simples. Não há expansão de
`$VAR`, `~`, glob, redirecionamento, substituição de comandos ou shell. Aspas
incompletas são rejeitadas. Por exemplo:

```bash
CPPFLAGS='-I"include com espaços" -DNAME="valor com espaços"' \
CXXFLAGS='-O2 -Wall -Wextra' LDLIBS='-pthread' cxx_execute hello.cpp
```

`--compiler` e `compiler` recebem um caminho/nome de executável, sem argumentos
embutidos. `CXX='ccache g++'` é uma cadeia de invocação opaca e executa sem cache
persistente da ferramenta. Caminhos relativos nas flags são relativos ao cwd
original. `pch_header` em configuração é relativo ao arquivo de configuração;
`--pch` é relativo ao cwd.

A identificação do compilador (sondagens, closure da toolchain com hash,
search paths, capacidades) fica em cache por usuário e não depende da pasta
do script: um script numa pasta nova reaproveita a identidade já descoberta, e
a pasta dele entra depois, como `-iquote` à frente das demais e como raiz de
include. O cwd só entra nessa chave quando a descoberta lê um caminho relativo
a ele: um operando relativo de `-I`, `-iquote`, `-isystem`, `-idirafter`,
`-include`, `-imacros`, `-isysroot`, `--sysroot`, `-B`, `-L`, `-T` ou
`-fuse-ld=`, ou uma entrada relativa (ou vazia) em `PATH`, `CPATH`,
`CPLUS_INCLUDE_PATH`, `C_INCLUDE_PATH`, `LIBRARY_PATH`, `COMPILER_PATH`,
`LD_LIBRARY_PATH` ou `GCC_EXEC_PREFIX`.

Flags diferentes (outro `.cxx.conf`, outro `-O`, outra `-l`) pedem sondagens
próprias, mas não um novo hash da toolchain: os registros dos arquivos já
lidos com o mesmo driver (`metadata/compiler-files-*`) são reaproveitados
quando metadados e alvo de symlink coincidem, a mesma confiança da validação
por `stat` de cada execução. `--verbose` mostra `Toolchain files: N hashed,
M reused`.

Se o compilador não reconhecer `c++23`, o padrão automático tenta `c++2b` e
depois C++20, com diagnóstico de downgrade. Um padrão explicitamente escolhido
nunca é substituído. Opções que controlam a saída, a linguagem de entrada,
dependências e PCH são reservadas pelo launcher.

### Inspecionar, salvar e editar a configuração

Três operações administrativas trabalham sobre as camadas sem executar
script algum. Não compilam, não varrem dependências, não consultam
`pkg-config` nem identificam a toolchain: só leem e escrevem arquivos de
configuração. Aceitam as opções de configuração da CLI e `--script ARQ` para
escolher o script (e, com ele, o diretório da camada local).

| Operação | Camadas | Padrão |
| --- | --- | --- |
| `--dump-config[=CAMADA]` | `local`, `global`, `script`, `effective` | `script` com `--script`, senão `local` |
| `--save-config[=CAMADA]` | `local`, `global`, `script` | idem |
| `--edit-config[=CAMADA]` | `local`, `global`, `script` | idem |
| `--unset-config=CHAVE` | a de `--save-config`/`--dump-config`/`--edit-config` | idem; sozinha, implica `--save-config` |
| `--clear-config=LISTA` | idem | idem |

```bash
cxx_execute --dump-config                                # ./.cxx.conf normalizado
cxx_execute --dump-config=effective --script tool.cpp    # tudo junto, para inspeção
cxx_execute --dump-config --script tool.cpp --modules    # prévia do save, sem gravar
cxx_execute --save-config --cxxflag=-Wall --no-pch       # ./.cxx.conf
cxx_execute --save-config --script tool.cpp --package=zlib
cxx_execute --save-config=global --cache=strict --cache-size-mb=4096
cxx_execute --unset-config=cxxflags --script tool.cpp    # volta a herdar
cxx_execute --clear-config=ldlibs                        # ldlibs = [] na camada
EDITOR=nano cxx_execute --edit-config --script tool.cpp
```

**Dump.** A saída é sempre aceita pelo parser. O dump de uma camada lista as
chaves do arquivo em forma canônica (ordem fixa, aspas duplas, o antigo
`validate_external_dependencies` como `cache`), com os caminhos relativos como
escritos: vale no mesmo lugar do arquivo. Com opções de configuração na CLI,
mostra como a camada ficaria depois do `--save-config` equivalente, sem gravar.
O dump `effective`, só quando pedido explicitamente, junta as camadas e a
CLI: é uma representação **para inspeção**. O parser a aceita como
configuração de script (caminhos absolutos; `cache_size_mb` vira comentário,
por ser só global), mas reutilizá-la como camada repete o que essa camada
herda: listas acumulam entre camadas, então flags, pacotes e caminhos
herdados passariam a valer duas vezes. Para mudar a configuração, altere uma
camada com `--save-config`, `--unset-config` ou `--edit-config`. Políticas `auto` aparecem como `auto`, com um comentário dizendo o que
decide cada uma por build; `auto` forçada a desligar por
`dependency_tracking = false` aparece como `false`. O ambiente (`CXX`,
`CPPFLAGS`, `CXXFLAGS`, `LDFLAGS`, `LDLIBS`, `CXX_MODULE_PATH`) aparece só em
comentários, nunca como valor: ele é reaplicado a cada execução. Quando as
camadas intercalam `cppflags` e `cxxflags`, a ordem de compilação é mantida
inteira em `cxxflags`. Quando a CLI e o ambiente contribuem para a mesma lista,
a ordem real (ambiente antes da CLI) não cabe num arquivo: o dump emite um
aviso no stderr e na saída.

**Save.** Grava somente as propriedades pedidas explicitamente na CLI, na
camada escolhida. Cada chave pedida é substituída por inteiro (repetir o mesmo
comando não duplica flags); as demais chaves, comentários, linhas em branco e
a ordem do arquivo são preservados, inclusive o comentário ao fim da linha
alterada. Valores herdados de outras camadas, do ambiente e os padrões nunca
são gravados. `--pch-default` grava sempre `pch = true` e `pch_header = ""`:
a escolha do header embutido continua valendo mesmo que uma camada inferior
passe a nomear outro header depois. Caminhos dados na CLI são relativos ao diretório
atual e são gravados relativos ao arquivo quando estão abaixo dele, senão
absolutos; na camada global, sempre absolutos.

| Opção | Chave |
| --- | --- |
| `--compiler` | `compiler` |
| `--standard`, `--optimization` | `standard`, `optimization` |
| `--cache-size-mb` (só global) | `cache_size_mb` |
| `--pch ARQ`, `--pch-default`, `--no-pch` | `pch`, `pch_header` |
| `--cppflag`, `--cxxflag`, `--ldflag`, `--lib` | `cppflags`, `cxxflags`, `ldflags`, `ldlibs` |
| `--cache`, `--jobs` | `cache`, `jobs` |
| `--workspace`, `--artifacts`, `--[no-]compile-commands` | `workspace`, `artifacts`, `compile_commands` |
| `--[no-]dependency-tracking`, `--[no-]modules`, `--[no-]auto-link` (e `=on\|off\|auto`) | `dependency_tracking`, `modules`, `auto_link` |
| `--module-path`, `--[no-]default-module-paths` | `module_paths`, `default_module_paths` |
| `--package`, `--source` | `packages`, `sources` |

Opções de uma execução só (`--rebuild`, `--rebuild-pch`, `--verbose`,
`--timings`, `--metrics`, `--time-trace`) são ignoradas com um aviso;
argumentos do programa e um script posicional são recusados (use `--script`).
São erros, sem gravar nada: `--static` (não tem chave); `--cppflag` depois de
`--cxxflag` (um arquivo aplica todos os `cppflags` antes dos `cxxflags`, então
essa ordem não pode ser registrada fielmente); `--workspace` na global;
`--source` fora da camada do script; `--cache-size-mb` fora da global; e um
arquivo existente inválido (corrija-o com `--edit-config`). `--standard`,
`--optimization` e `--cache-size-mb` também valem numa execução comum, como
as demais opções.

**Unset e clear.** `--unset-config=CHAVE` (repetível) remove a chave da camada
escolhida, com o comentário da própria linha: a camada volta a herdar o valor
das inferiores (ou o padrão). `cache` remove também o antigo
`validate_external_dependencies`. Uma camada que fica sem nenhuma linha é
removida; comentários a mantêm. `--clear-config=LISTA` grava a lista da camada
vazia (`cxxflags = []`). Listas acumulam entre camadas: uma lista vazia não
acrescenta nada, mas também não apaga as entradas herdadas, e não existe
forma de anulá-las numa camada superior. `--clear-config` vale para
`cppflags`, `cxxflags`, `ldflags`, `ldlibs`, `packages`, `module_paths` e
`sources`; chaves desconhecidas, `--clear-config` de algo que não é lista e
uma chave alterada e removida no mesmo comando são erros. Sem outra operação,
as duas opções implicam `--save-config`; com `--dump-config=CAMADA`, mostram a
prévia.

Duas chaves não têm forma de voltar ao padrão por opção quando uma camada
inferior as define: `compiler` (o padrão é procurar no `PATH`) e `workspace`
(o diretório do script). Use `--unset-config` na camada que as define, ou
`--edit-config` (`workspace = ""`).

**Edit.** Abre uma cópia da camada em `$VISUAL`, senão `$EDITOR`, senão `vi`
(palavras separadas como nas variáveis de flags, sem shell). Opções de
configuração na CLI são aplicadas à cópia antes de abri-la; um arquivo novo
começa com um comentário-modelo, e nada é criado se ele não for alterado. Um
arquivo inválido pode ser aberto para correção. Status diferente de zero do
editor cancela a operação. Em terminal, um resultado inválido oferece reabrir
o editor; fora dele, a cópia editada é mantida e o caminho é informado.

**Publicação.** Save e edit validam o texto novo com o próprio parser,
junto com as camadas inferiores (a camada local é validada sobre a global; a do
script, sobre ambas), incluindo as combinações de políticas: `modules = true`
salvo sobre uma global com `pch = true`, por exemplo, é recusado. O arquivo é
escrito num temporário ao lado, conferido, sincronizado e renomeado sobre o
original: em qualquer falha o arquivo anterior permanece intacto. As permissões
do arquivo são mantidas e um symlink é seguido (o alvo é substituído, não o
link). Escritas concorrentes do launcher no mesmo arquivo são serializadas por um
lock no cache (`locks/config-<hash do caminho resolvido>.lock`): cada save lê,
altera e publica com o lock, então saves simultâneos de chaves diferentes não
perdem atualizações. A edição não segura o lock enquanto o editor está aberto;
ao terminar, toma o lock, confere que o arquivo não mudou e só então publica
(se mudou, recusa e mantém a cópia editada). Editores externos que gravam o
arquivo diretamente não participam do lock.

## PCH e semântica do fonte

PCH fica desativada por padrão. Use `--pch-default` para ativar o agregador
embutido, `--pch prefix.hpp` para um header personalizado, ou `pch = true` na
configuração (com `pch_header` opcional). `--no-pch` desativa mesmo quando a
configuração a habilita. `--pch-default` também substitui um header personalizado
da configuração pelo agregador embutido. `--rebuild-pch` habilita e reconstrói a
PCH e o executável; combinar com `--no-pch` é um erro.

A PCH é um **prefixo incluído antes do script**. Isso significa que uma macro
como `_GLIBCXX_DEBUG`, que configura um header pré-incluído, precisa ser uma
flag `-D` ou exigir `--no-pch`; defini-la depois no fonte não reconfigura a PCH.
Os headers do agregador também ficam implicitamente disponíveis. Para validar
que o programa declara todos os seus includes, compile com `--no-pch`. A PCH
vale para scripts de uma unidade: com `--source`/`sources` ela é recusada com
erro (antes era ignorada em silêncio), assim como com módulos.

GCC usa `.gch` com header sentinela para impedir fallback silencioso. Clang usa
`-include-pch`.

A validade de uma PCH é decidida pelo launcher, não pelo compilador. O manifest
da PCH registra todas as entradas do depfile (inclusive headers de sistema e
transitivos) com metadados em nanossegundos, alvo de symlink e SHA-256; no modo
de validação completa, também os diretórios de busca. As verificações dos
compiladores são só uma segunda barreira, e insuficientes isoladamente
(verificado com GCC 13/14 e Clang 18–23):

| Situação | GCC | Clang | Launcher |
|---|---|---|---|
| Conteúdo de header alterado | aceita a PCH obsoleta | rejeita se tamanho ou mtime (em segundos) mudou | MISS por metadados + hash |
| Mesmo tamanho e mesmo mtime | aceita | aceita | MISS (ctime/inode + hash) |
| Header transitivo removido | aceita | rejeita | MISS |
| `touch` com conteúdo idêntico | aceita | rejeitaria sem `-fpch-validate-input-files-content` | HIT, metadados atualizados |
| Novo header que sombreia outro | aceita | aceita | MISS no modo completo |

No Clang, `-fpch-validate-input-files-content` é usado na construção e no uso
quando a sonda de capacidades o aceita: um mtime diferente é resolvido pelo
conteúdo, e uma PCH com headers apenas tocados (checkout, restauração) continua
válida. Uma entrada alterada após ser lida durante a construção da PCH (mtime
ou ctime posterior ao início) impede a publicação: a compilação usa o prefixo
textual. Se o compilador rejeitar uma PCH que o launcher considerou válida, ela
é reconstruída no máximo uma vez por execução. As flags de compilação fazem parte da chave da PCH; flags de
exclusivamente de link não são aplicadas à sua construção. Opções de efeito
duplo, como `-pthread` em `LDLIBS`, também configuram a PCH. Flags de compilação
em categorias de link fora desse conjunto desativam o cache conservadoramente. Uma compilação com PCH que falha é
verificada com uma unidade mínima independente; só uma PCH rejeitada provoca
reconstrução e uma nova tentativa. Erros comuns do script não regeneram a PCH.

O fonte é copiado para um diretório privado contendo somente a unidade de
tradução; o shebang vira uma linha vazia. `#line` preserva nomes e números de
linha, e `-iquote` dá prioridade ao diretório do script sobre os diretórios de
busca explícitos. O cwd não muda. Usar stdin diretamente não preservava essa
prioridade nos compiladores testados. O stdin do programa nunca é consumido.

`__FILE__`, `__LINE__` e `std::source_location` são testados. Extensões que
observam o arquivo físico, como `__BASE_FILE__`, podem mostrar o temporário.
Nomes com espaços, aspas, Unicode e quebras de linha funcionam para o script;
headers com nomes que o próprio compilador/depfile não representa podem causar
diagnóstico ou desativação do cache. Nenhum desses nomes é executado pelo shell.

## Contrato do cache e concorrência

Local: `$XDG_CACHE_HOME/cxx_execute`, ou `~/.cache/cxx_execute`. Valores XDG
relativos são ignorados. Subdiretórios: `pch`, `binaries`, `metadata`,
`temporary` e `locks`. O diretório da ferramenta deve pertencer ao usuário,
ter modo 0700 e não ser um symlink. O cache não deve ser compartilhado entre
usuários ou máquinas. Ancestrais acessíveis por outros usuários também não
podem permitir escrita por grupo/outros, exceto diretórios com sticky bit
(como `/tmp`). Permissões inseguras produzem um erro, sem alteração silenciosa
das permissões existentes.

As chaves usam SHA-256 e serialização binária com comprimentos explícitos.
No modo padrão, um registro compacto associa o conteúdo do script e suas opções
ao executável publicado. O hit verifica apenas esse artefato local, preservando
as verificações de permissões, symlinks e integridade do binário; não carrega o
manifest de dependências externas nem exige que o compilador continue instalado.
Um cache antigo sem esse registro passa uma vez pelo lookup completo para criá-lo.

No modo `strict`, aplica-se a validação completa:
Metadados incluem dispositivo, inode, tamanho, permissões, mtime e ctime em
nanossegundos, caminho resolvido e hash. Arquivos inalterados não são relidos.
Um timestamp alterado com conteúdo igual permite atualizar os metadados sem
recompilar. O contrato pressupõe filesystem local com metadados confiáveis;
não cobre adulteração pelo mesmo usuário, restaurações que falsifiquem também
ctime/inode, ou modificações concorrentes após a última validação.

Em misses e recompilações, dependências de compilação usam `-MD`, incluindo
headers de sistema. As da PCH
são armazenadas separadamente e incorporadas à validade do binário. GNU ld e
lld fornecem depfiles com bibliotecas estáticas, objetos e scripts de link.
No modo de validação completa, as consultas de include também são
validadas, para detectar arquivos novos que alterem a resolução: cada
`#include`, `#include_next`, `#embed` e `__has_include` escrito nos arquivos
lidos pela compilação (inclusive em ramos inativos, wrappers como
`FMT_HAS_INCLUDE(<x>)` e macros que nomeiam um header) é resolvido ao longo
dos diretórios de busca, e o estado de cada candidato até o arquivo encontrado
(ausente, arquivo ou diretório) é registrado. Um componente ausente cobre
todos os candidatos abaixo dele. Includes calculados por macros opacas e
pré-includes implícitos (`stdc-predef.h`, `-include`) são limitados pelos
arquivos que encontraram; o GCC também tem os `.gch` candidatos observados.
O custo acompanha as dependências do script, não o tamanho das pastas: scripts
independentes na mesma pasta, ou projetos vizinhos, não se invalidam entre si.
Só uma consulta cujo nome de header não pode ser determinado
(`__has_include(MACRO)` sem definição literal) recai na varredura recursiva
dos diretórios de busca, limitada a 20000 entradas; ultrapassar o limite
desativa a reutilização daquela compilação, nunca a compilação em si.

Wrappers, opções não classificadas, opções opacas de linker, plugins, response
files, consultas opacas
de existência de headers no código do usuário, macros temporais e depfiles
ambíguos executam sem reutilização persistente. O modo verbose informa a razão.
O filtro é conservador: pode desativar o cache por um token em um comentário.
Não há parser C++ próprio. Compiladores e bibliotecas padrão instalados são
considerados ferramentas confiáveis; arquivos ocultos lidos por extensões
arbitrárias não fazem parte do contrato suportado. Os diretórios de configuração
informados pelo Clang são observados: a presença de arquivos `.cfg` potencialmente
implícitos desativa a reutilização, assim como uma busca de configuração que
não possa ser inspecionada. `--config`, LTO e plugins também usam BYPASS.

Na compilação, os filtros conservadores de flags e conteúdo continuam aplicáveis
aos dois modos. O registro e a validação das consultas de include só ocorrem
no modo `strict`, inclusive na construção da PCH; o cache de varreduras
(`dependency_tracking`) as registra em qualquer modo. Uma PCH reutilizada durante uma compilação
continua validando os arquivos de que depende para evitar usar headers obsoletos.

### Artefatos e store local

Cada produto de build é descrito por um `ArtifactKind` (PCH, interface de
módulo, header unit, objeto, executável, depfile, varredura de dependências,
resolução de pacotes) com identidade, toolchain, flags, entradas, artefatos
requeridos, política de validação e caminho publicado. A identidade é o
SHA-256 de tipo, identidade da toolchain, flags, chave das entradas e
identidades requeridas; o caminho separa por toolchain
(`objects/<toolchain>/<identidade>.o`). PCH, executáveis, objetos, interfaces
de módulo (BMI/CMI), varreduras e resoluções de pacotes são produzidos hoje;
header units têm tipo definido, mas não são construídas.

Além do cache global, um workspace pode ter um store local `.cxxexecute/`
(`objects`, `modules`, `pch`, `deps`, `bin`, `metadata`, `temporary`, `locks`
e um `.gitignore` que ignora tudo). A raiz do workspace é o diretório do script,
ou `--workspace DIR` / `workspace = "dir"` na configuração do script ou no
`.cxx.conf` do diretório; não há
busca em diretórios ancestrais. O store só é criado quando um artefato precisa
dele: scripts simples não deixam nada ao lado dos fontes, e o compilador
continua sendo executado no cwd do usuário, com saídas e depfiles no cache. O
store exige diretórios privados (0700) do usuário, recusa symlinks e
diretórios cujos ancestrais outros usuários possam alterar, publica por rename
atômico a partir de `temporary/`, usa locks por identidade, e só é removido se
for de fato um store e nenhuma publicação estiver em andamento. Diretórios
`.cxxexecute` nunca são observados como diretórios de busca, então publicações
não invalidam scripts. Opções de módulos passadas pelo usuário (`-fmodule*`)
continuam desativando o cache e mantêm a semântica do compilador (por exemplo
`gcm.cache/` no cwd); com `modules = true` o launcher gerencia as interfaces
ele mesmo, sempre no store, e nunca cria `gcm.cache/`.

Enquanto um artefato está em uso (um objeto sendo ligado, uma BMI sendo
importada, uma PCH carregada), o processo mantém uma *lease*: lock
compartilhado do store e de `locks/<tipo>-<id>.lease`. A remoção (`cache
clean`, limite de tamanho, `clean-workspace`) toma esses locks de forma
exclusiva e não bloqueante, e pula o que estiver em uso. Artefatos do store
global entram na limpeza por idade (LRU) junto com os binários.

Cada geração de um artefato é um arquivo próprio, nomeado pelo conteúdo
(`<id>-<digest16>.o`, `.bmi`...): republicar a mesma identidade (um header
editado muda os bytes, não a identidade) nunca substitui o arquivo que um
consumidor obteve. A geração anterior é apagada na publicação se ninguém a
usa; se há uma lease, um marcador `metadata/<toolchain>/<tipo>-<id>.superseded-<arquivo>`
a entrega à limpeza, que a remove quando a lease termina.

Locks por chave permitem scripts diferentes em paralelo. Compilações publicam
binários completos por rename atômico, seguidos de manifests atômicos. Entradas
incompletas ou alteradas são misses. Cache hits não carregam PCH nem iniciam
compiladores. Registros idênticos são deduplicados, e a resolução de ancestrais
é compartilhada dentro de cada validação, mantendo a verificação de symlinks. A execução é feita por descritor aberto, fechando os descritores
internos durante `exec`; argumentos, ambiente, cwd, umask, stdin/stdout/stderr
e sinais permanecem os do programa Linux.

A limpeza automática ocorre após compilações, por idade de publicação, sem
escritas de recência a cada hit. Ela é amortizada: cada build soma os bytes que
publicou (binário, PCH, artefatos do store global) num estado pequeno
(`metadata/collection`). A varredura completa, que percorre todas as entradas,
só roda quando esses bytes chegam a 1/16 do limite (128 MiB no padrão), quando
a última tem mais de 24 h, ou quando o estado falta ou é inválido. Nos demais
builds, a limpeza custa a leitura desse estado. O cache pode passar do limite
por essa fração (mais a saída de um build) por até 24 h. Hits nunca limpam.
`--verbose` mostra `Cache collection: deferred (...)` ou o motivo da
varredura. O limite é flexível enquanto artefatos estão em uso. Locks não bloqueantes e `ETXTBSY` evitam remover executáveis ativos.
`cache clean` também respeita processos em andamento, remove metadados e limpa
temporários abandonados que possuem uma lease liberada. O limite contabiliza
artefatos, manifests e temporários; arquivos de lock são pequenos e estáveis.
Um SIGKILL entre criar o diretório temporário e criar sua lease pode deixar um
diretório órfão que exige remoção manual com os launchers parados. Locks não são
apagados, para não criar duas instâncias de lock para a mesma chave.

## Descoberta de dependências e pacotes

`scan` e `packages` inspecionam dependências **sem compilar nem executar** o
programa. A execução normal só os usa quando uma política pede (veja
[Builds com políticas](#builds-com-políticas-vários-arquivos-módulos-e-pacotes));
por padrão ela continua lendo os depfiles escritos durante a compilação e
nunca inicia um scanner.

```sh
cxx_execute scan app.cpp                       # texto
cxx_execute scan --format=json main.cpp a.cppm b.cppm
cxx_execute scan --format=dot --backend=clang *.cppm | dot -Tsvg > deps.svg
cxx_execute scan --resolve uses_libxml.cpp     # includes ausentes → pacotes
cxx_execute scan --package=openssl --static tls.cpp
cxx_execute packages find curl/curl.h SDL2/SDL.h
cxx_execute packages resolve --static libcurl zlib
cxx_execute packages refresh
```

Um script chamado `scan` ou `packages` continua executável com `--`
(`cxx_execute -- scan`). As opções `--format`, `--backend`, `--resolve` e
`--no-scan-cache` só valem para esses comandos; `--package` e `--static`
valem também para a execução.
O código de saída é 0 quando não há problemas, 1 quando há (dependência não
resolvida, varredura incompleta, problema no grafo de módulos ou resolução
ambígua) e 2 para uso incorreto.

### Modelo

Cada unidade produz um `DependencyScanResult`: arquivos com papel (fonte,
header local, header de sistema, recurso da toolchain, `-include`, `-imacros`,
PCH) e evidência (**observado** pelo compilador ou **inferido** pelo launcher),
módulos fornecidos e requeridos (nomeados, partições, header units), includes
ausentes e um status: `complete`, `partial` (há includes ausentes),
`inconclusive` (construções que um depfile não representa — a mesma política
conservadora da execução, descrita abaixo), `unsupported` ou `invalid`.

A política de riscos de pré-processamento (`PreprocessingHazards`) acumula
evidências de todos os arquivos lidos por uma unidade: macros de relógio
(`__TIME__`, `__DATE__`, `__TIMESTAMP__`) em qualquer arquivo; `__has_include`,
`__has_embed`, `#embed`/`%:embed` e `.incbin` em arquivos que não são de
sistema. Colagem de tokens (`##` ou `%:%:`) só conta quando algum arquivo que
não é de sistema escreve um identificador que é prefixo próprio de um desses
nomes (por exemplo `__TI` ## `ME__`); sem isso a colagem não consegue formar
uma consulta ao sistema de arquivos ou ao relógio. Assim o `##` de
`static_assert` do GLM não impede mais o cache, e o caso duvidoso continua
inconclusivo. Os metadados de cada entrada são coletados numa janela de tempo
aberta antes do compilador/scanner começar; um arquivo cujo mtime ou ctime cai
dentro da janela foi alterado durante a leitura e o resultado não é guardado
("input changed while scanning"). Um depfile é o conjunto transitivo de arquivos
lidos, não as arestas entre includes, e o grafo não inventa essas arestas.

### Backends

| Backend | Quando | Como |
|---|---|---|
| `legacy` | padrão para unidades sem módulos | pré-processador real com `-M -MG`; `-MG` só identifica includes ausentes, e o resultado deixa de ser completo |
| `gcc` | GCC 14+ e unidades com `module`/`import` | `-fmodules-ts -fdeps-format=p1689r5` + depfile no mesmo processo |
| `clang` | Clang e unidades com módulos | `clang-scan-deps -format=p1689` da mesma versão (major.minor) do Clang selecionado, + depfile; várias unidades numa única compilation database |

O `clang-scan-deps` escolhido (ao lado do driver, depois `clang-scan-deps-<major>`
e `clang-scan-deps` no `PATH`) fica registrado por identidade da toolchain
(`metadata/compiler-scanner-*`) e é revalidado pelo `stat` das pastas
consultadas e do próprio scanner; uma mudança em qualquer um deles repete a
identificação (dois `--version`). Com uma entrada relativa no `PATH`, a escolha
depende do cwd e não é guardada.

`auto` escolhe `legacy` salvo quando a unidade declara ou importa módulos. Isso
é um teste léxico, nunca tomado como fato. Ele junta linhas de continuação e
ignora comentários, strings, raw strings, literais de caractere e linhas `#`.
No início de uma linha, aceita `export` opcional seguido de `module` (com
identificador, `:` ou `;` depois) ou de `import` (com identificador, `:` sem
`::`, `<...>` ou `"..."` depois). Código condicional não é avaliado. O mesmo
teste encontra os header units recusados com `--modules` e decide o
`modules = auto` (abaixo). Com módulos desligados, uma compilação que falha no
caminho tradicional (sem varredura) num script com módulos ganha a dica de
usar `--modules=auto`. Se um header incluído importar módulos, a varredura
`auto` é refeita com o backend de módulos; com `--backend=legacy` explícito o
resultado fica `inconclusive`. Com `modules = true`, a execução usa sempre o
backend de módulos. O backend pedido faz parte da identidade do resultado
armazenado. Se o scanner falha, a unidade é pré-processada e o resultado diz
que as dependências de módulo são desconhecidas. `-fmodules` nunca é usado no Clang. Limitações medidas no GCC 14:
não há `--compile-std-module` nem `-fmodules` (GCC 15), então `import std` não
tem provedor (é um erro claro na execução); `-fmodules-ts` define `__cpp_modules` (avisado quando um arquivo o
testa); uma PCH é rejeitada ou ignorada em unidades `-fmodules-ts`, e um prefixo
não pode preceder a declaração de módulo, por isso não é aplicado a unidades de
módulo. O GCC também trata como o mesmo arquivo dois headers `#pragma once` de
conteúdo e mtime idênticos e omite o segundo do depfile; a varredura avisa.

O grafo (`DependencyGraph`) usa apenas as unidades informadas, sem supor que o
nome do módulo é o nome do arquivo. Ele calcula a ordem dos provedores e aponta
ciclos de módulos (com o caminho), provedores ausentes ou duplicados, partições
importadas por outro módulo, includes não resolvidos, varreduras incompletas e
toolchains diferentes. Ciclos de include protegidos por guards não são
problemas.

Resultados completos ficam no store global (`DependencyScan`). A identidade
cobre o fonte, a toolchain, o backend e a versão do scanner, as flags efetivas,
a PCH, o cwd, o ambiente relevante e a versão do formato. A validade cobre os
headers lidos e os diretórios de busca, inclusive o de cada unidade, de modo que
um header novo que sombreie outro invalida o resultado. Resultados parciais ou
inconclusivos nunca são armazenados.

Do fonte, a identidade guarda a **assinatura de dependências**, não o texto
inteiro. A assinatura é formada por cada linha de diretiva (`#` ou `%:`, depois
da junção de linhas) e cada linha de `module`/`import`, na ordem e com o número
da linha física. É a mesma visão que o `clang-scan-deps` tem ao minimizar um
fonte às suas diretivas.

O resto do texto não muda o que é incluído ou importado. Assim, editar o corpo
do programa (`std::println("Texto alterado")`) reaproveita o scan, e só a
unidade é recompilada. Mudar um include, uma macro, uma condição ou um import,
ou deslocar uma diretiva para outra linha, refaz o scan.

Não há assinatura, e vale o texto inteiro, quando o resto pode importar ou
quando a tokenização do launcher pode divergir da do compilador:

- `_Pragma`, `__pragma` ou `__COUNTER__` fora de comentários e literais;
- comentário de bloco ou raw string sem fechamento;
- linha de `import`/`module` continuada na linha seguinte.

Depois do scan, o fonte é relido e precisa ter a mesma assinatura; senão o
resultado não é armazenado.

### Pacotes

1. **pkg-config/pkgconf** (`PKG_CONFIG` seleciona a implementação): versões,
   `--cflags` e `--libs` na ordem informada, com opções repetidas e opções de
   efeito duplo como `-pthread`; `--static` inclui `Requires.private` e
   `Libs.private`; a proveniência lista os `.pc` usados.
2. **Descoberta reversa** (header → pacote → módulo → flags). No Debian, Ubuntu
   e Mint usa as listas de arquivos do dpkg (respeitando `DPKG_ADMINDIR`). O
   módulo escolhido é aquele cujo `-I` cobre o diretório do header, sem supor
   que pacote, header e módulo tenham o mesmo nome. Um header no caminho padrão
   do compilador associa o único módulo do pacote. O resultado é `reliable`,
   `ambiguous` (vários módulos; escolha com `--package`) ou `inconclusive`
   (sem metadados; sugere só um `-I` de compilação, nunca flags de link).
   Interfaces RPM e Pacman existem e se declaram indisponíveis.
3. **Includes ausentes** (`scan --resolve`): resolve os headers que `-MG`
   reportou e repete a varredura com as novas flags até estabilizar. Para quando
   não há progresso, quando o conjunto ausente se repete ou após 4 rodadas.

Nada é instalado nem baixado, e nenhum script de configuração de terceiros é
executado. Headers da biblioteca padrão não geram bibliotecas. As resoluções
ficam no store (`PackageResolution`) e são invalidadas por `.pc`, diretórios do
`pc_path`, banco do dpkg e listas dos pacotes donos; `packages refresh` as
descarta.

As buscas reversas usam um índice SQLite em `<cache>/packages/`, carregado com
`dlopen("libsqlite3.so.0")` apenas por esses comandos (o launcher não liga
SQLite). Guarda só caminhos sob diretórios `include/` e é atualizado de forma
incremental. Enquanto o diretório `info/` e o arquivo `status` do dpkg não
mudam, nada mais é examinado; caso contrário, só as listas alteradas são
relidas, e `packages refresh` verifica todas. Sem libsqlite3, ou com
`CXX_EXECUTE_DPKG_INDEX=0`, as listas são lidas diretamente.
`CXX_EXECUTE_CLANG_BATCH=0` faz o Clang varrer uma unidade por processo. Os
números estão em [benchmarks/RESULTS.md](benchmarks/RESULTS.md).

## Builds com políticas: vários arquivos, módulos e pacotes

Sem nenhuma opção nova, a execução é a mesma de antes: uma unidade, o
depfile do compilador como fonte de dependências, nenhum scanner, nenhuma
thread de trabalho, nenhuma consulta a pacotes e nenhum `.cxxexecute/`. As
chaves de cache antigas continuam válidas. As políticas são independentes e
desligadas por padrão, exceto módulos e rastreamento, que são `auto`; valem na
CLI e em qualquer camada de configuração (global, `.cxx.conf` do diretório e a
do script; a CLI sobrepõe todas). O auto-link
em `auto` não muda um build que funciona: só age depois de uma falha.

| Política | CLI | Configuração | Efeito |
|---|---|---|---|
| rastreamento | `--[no-]dependency-tracking`, `--dependency-tracking=on\|off\|auto` | `dependency_tracking = true\|false\|"auto"` | varre as unidades antes do build (scan com cache); `auto` (padrão): quando módulos ou auto-link precisam |
| auto-link | `--[no-]auto-link`, `--auto-link=on\|off\|auto` | `auto_link = true\|false\|"auto"` | liga os pacotes dos headers incluídos (implica rastreamento); `auto` (padrão): só depois de um build que falhou com símbolos indefinidos ou header ausente, e só se acha um pacote |
| caminho de módulos | `--module-path=DIR`, `--no-default-module-paths` | `module_paths = ["dir"]`, `default_module_paths = false`; ambiente `CXX_MODULE_PATH` | onde `import nome;` procura interfaces (ver [descoberta de módulos](docs/module-discovery.md)) |
| módulos | `--[no-]modules`, `--modules=on\|off\|auto` | `modules = true\|false\|"auto"` | constrói os módulos nomeados declarados e importados (implica rastreamento); `auto` (padrão): quando uma unidade os declara ou importa |
| pacotes | `--package=MOD` | `packages = ["MOD"]` | flags do pkg-config, sem varredura |
| estático | `--static` | — | metadados `Requires.private`/`Libs.private` |
| unidades | `--source=ARQ` | `sources = ["a.cpp"]` (só no script, relativo a ele) | mais unidades de tradução |
| artefatos | `--artifacts=global\|workspace` | `artifacts = "workspace"` | objetos e BMIs no cache do usuário ou em `<workspace>/.cxxexecute` |
| banco de compilação | `--[no-]compile-commands` | `compile_commands = true` | `.cxxexecute/compile_commands.json` |
| paralelismo | `--jobs=N\|auto` | `jobs = 4` | unidades compiladas em paralelo |

Combinações inválidas são erros de uso (código 2) com a origem da escolha:
módulos ou auto-link com rastreamento explicitamente desligado; módulos com
PCH (o GCC rejeita PCH em unidades de módulo e um prefixo não pode preceder a
declaração de módulo); `--static` sem pacotes nem auto-link; o próprio script
listado em `sources`; `sources` fora da configuração do script.

### Plano de build

`--verbose` mostra o plano (`BuildPlan`) antes de executá-lo, com as tarefas,
suas dependências, os artefatos e as flags efetivas:

```text
Build plan: Scan -> Resolve -> BuildModule -> CompileObject -> Link -> Execute
  [0] Scan main.cpp, m.cppm
  [1] BuildModule m.cppm (after 0)
  [2] CompileObject main.cpp (after 0 1)
  [3] Link main.cpp (after 1 2)
  [4] Execute main.cpp (after 3)
```

Os fluxos são: tradicional (`CompileAndLink`), PCH (`PreparePCH ->
CompileAndLink`), rastreamento (`Scan -> ...`), pacotes (`Resolve -> ...`),
programa de várias unidades (`CompileObject`s e `Link`) e módulos
(`BuildModule` na ordem do grafo). Um hit direto não monta plano: lê o recibo
do binário e executa (verificado por strace nos testes: nenhum processo além do
programa e nenhum acesso ao store).

Cada unidade vira um objeto com identidade própria (conteúdo, toolchain, ABI,
biblioteca padrão, flags efetivas e, para importadores, os digests das BMIs de
todo o fecho transitivo). O escalonador compila em paralelo o que não depende
de nada pendente; um objeto já publicado e válido é reutilizado ("Object cache:
HIT"), então editar uma unidade recompila só ela, e o link usa os demais. A
validade de cada objeto é o manifest do seu depfile. Publicações usam rename
atômico, lock por identidade (duas execuções concorrentes do mesmo projeto
constroem cada artefato uma vez) e *update-if-changed* para o banco de
compilação. O launcher nunca escreve ao lado dos fontes, salvo o store
`.cxxexecute/` quando pedido; `cache clean-workspace [DIR]` o remove (e
recusa um diretório que não seja um store).

### Auto-link

Os headers considerados são os escritos em `#include` por unidades e headers
locais e que o compilador também observou (encontrados) ou reportou como
ausentes. Headers da biblioteca padrão e headers dentro dos diretórios das
próprias unidades não contam. Cada header passa pela descoberta reversa
(dpkg → `.pc` cujo `-I` cobre o diretório); só resultados `reliable`
contribuem. Um header encontrado em `/usr/include` também é resolvido: é o
caso de `sqlite3.h`, que compila sem flags mas precisa de `-lsqlite3`. As
flags dos pacotes entram na identidade de toolchain/flags e, se mudam as
flags de compilação, a varredura é refeita (no máximo 3 rodadas). Depois do
link, cada `-l` é confirmado pelo depfile do link (`Link: -lcurl ->
/usr/lib/.../libcurl.so`). Nada é instalado nem baixado, e nenhuma flag de
link é deduzida do nome do header.

```cpp
#!/usr/bin/env -S cxx_execute --auto-link
#include <curl/curl.h>
#include <sqlite3.h>
```

### Módulos

Com `modules = auto` (o padrão), o launcher ativa os módulos sozinho:

- Se o teste léxico encontra `module` ou `import` no script ou nas suas
  unidades (`sources`), o build usa o caminho de módulos, como com
  `--modules`. `--verbose` mostra `Modules: enabled (auto: ...)`.
- Sem evidência léxica, o build tradicional roda como antes, sem varredura e
  com as mesmas chaves de cache. O teste léxico não é tomado como prova de
  ausência: se esse build falha, o scanner do compilador (P1689 no GCC,
  `clang-scan-deps` no Clang) examina o script com os headers que ele inclui.
  Encontrando diretivas de módulo (um `import std;` dentro de um header, por
  exemplo), o build é refeito com módulos, sem mostrar os erros da primeira
  tentativa. Se não encontra, os erros aparecem como sempre. Com `modules =
  true` no `.cxx.conf`, o script pula essa primeira tentativa.
- `--no-modules` (ou `--modules=off`, `modules = false`) desliga tudo isso, e
  `dependency_tracking = false` também, porque módulos precisam da varredura.
  Uma PCH ativa com módulos detectados é erro de uso, com a sugestão de
  `--no-pch`.

Suporte medido (testes de integração em GCC 14 e Clang 23 com
clang-scan-deps):

| Recurso | GCC 14+ | Clang (scanner da mesma versão) |
|---|---|---|
| interfaces, partições de interface e internas, unidades de implementação, cadeias de módulos | sim | sim |
| BMI reduzida | — | `-fmodules-reduced-bmi` quando aceito |
| `import std` / `std.compat` | não (erro com sugestão) | com a libc++ selecionada (`-stdlib=libc++` ou padrão do Clang), via `-print-library-module-manifest-path` |
| header units (`import <x>;`) | não (erro) | não (erro) |
| ciclos e provedores ausentes | erro com o caminho | erro com o caminho |

O manifesto `libc++.modules.json` e os fontes que ele lista (`std.cppm`,
`std.compat.cppm`) são lidos como arquivos da toolchain: aceitos se pertencem
ao root ou ao usuário e nem eles nem o diretório são graváveis por outros (o
caso de uma libc++ instalada pela distribuição). Quando o `import std` não tem
provedor, o erro diz o motivo: GCC, biblioteca sem manifesto, manifesto
ausente ou não confiável. O caminho do manifesto é perguntado ao Clang uma vez,
com as flags de compilação, junto com a identificação da toolchain. Por isso
vale a biblioteca padrão efetivamente selecionada: `-stdlib=libc++`, ou um
Clang configurado para libc++ por padrão. O manifesto entra nos arquivos da
toolchain: mudá-lo muda a toolchain.

O launcher nunca troca a libstdc++ pela libc++ nem escolhe outro compilador
sozinho, porque isso pode mudar a ABI do programa. Quando falta o `std`, o erro
traz uma sugestão concreta. Ela vem de sondagens feitas só nesse caminho de
erro: a libc++ do mesmo Clang, ou um `clang++` (ou `clang++-N`) do `PATH` com
os módulos da libc++. Por exemplo:

```text
cxx_execute: import std: no standard library module source: the standard library these flags select has no module manifest (not installed: <NOT PRESENT>)
  hint: this Clang's libc++ has them: pass --cxxflag=-stdlib=libc++, or add cxxflags = ["-stdlib=libc++"] to ~/.config/cxx_execute/config.conf (libc++ and libstdc++ are not ABI-compatible: C++ libraries the script links must use the same one)
```

Escolhida a toolchain uma vez, na configuração global:

```toml
compiler = "/caminho/do/clang++"
cxxflags = ["-stdlib=libc++"]
```

o script do início roda sem flags (`chmod +x teste.cpp; ./teste.cpp`): o
`import std` ativa os módulos (`modules = auto`), o módulo `std` é construído
uma vez por toolchain e reutilizado por todos os scripts, e as execuções
seguintes são hits diretos. Ausente, as pastas de biblioteca do Clang são observadas, e
instalar os módulos da libc++ depois também muda a toolchain.

As BMIs/CMIs ficam no store (global ou do workspace), nunca em `gcm.cache/`.
O GCC recebe um `-fmodule-mapper` com os caminhos; o Clang recebe
`-fmodule-file=nome=caminho` para todo o fecho transitivo, porque não valida
uma BMI desatualizada — por isso a identidade de um importador inclui os
digests de todas as BMIs alcançáveis. O GCC grava a hora do build na CMI; o
launcher define `SOURCE_DATE_EPOCH=0` ao compilar interfaces (uma unidade com
macros de relógio é recompilada sem ele), então interfaces idênticas geram
arquivos idênticos.

Invalidação incremental: com GCC 14, mudar só o corpo de uma função não
inline numa interface gera a mesma CMI e os importadores são reutilizados. O
Clang 23 grava o hash do conteúdo de cada entrada na BMI, então qualquer
edição da interface recompila os importadores; para evitar isso, coloque as
definições em unidades de implementação (`module m;`), cuja edição recompila
só a própria unidade.

`import std` com Clang e libc++ compila `std.cppm`/`std.compat.cppm` uma vez
por toolchain e flags, no store global, compartilhados entre scripts. Use as
mesmas flags de biblioteca padrão no link (`ldflags = ["-stdlib=libc++"]`).
Quando a libc++ é a de uma toolchain privada (ao lado do
`libc++.modules.json`, fora dos diretórios padrão do loader), o link recebe
`-Wl,-rpath` para ela; sem isso o programa carregaria a libc++ mais antiga do
sistema.

### Descoberta automática de módulos

`import nome;` é resolvido sem `--modules`, `--source` ou `--package`. A busca
olha, nesta ordem:

1. a interface com o nome do módulo ao lado do script (`database.cppm`,
   `.ixx`, `.mpp`...; partição `m:p` em `m-p.cppm`);
2. os diretórios de `--module-path`, `CXX_MODULE_PATH` e `module_paths`;
3. `~/.local/share/cxx/modules`, o registro do `cxx_make_module` e
   `/usr/share/cxx/modules`;
4. os pacotes pkg-config que declaram `cxx_modules` / `cxx_module_<nome>` /
   `cxx_modules_manifest` (o módulo pode ter outro nome que o pacote:
   `httplib` em `cpp-httplib.pc`);
5. os manifestos da toolchain;
6. por último, BMIs pré-compiladas compatíveis.

As dependências transitivas são resolvidas até estabilizar, e cada interface
achada pelo nome é confirmada pelo scanner. Interfaces instaladas são
construídas uma vez e compartilhadas entre scripts. `cxx_execute modules
paths|capabilities|find|list|refresh` explica a busca. Os detalhes estão em
[docs/module-discovery.md](docs/module-discovery.md): precedência, contratos
de cache, integração com GCC e Clang, guia para quem empacota, ABI e
problemas comuns.

```cpp
#!/usr/bin/env -S cxx_execute
import std;
import database;     // ./database.cppm
import cpprequests;  // cpprequests.pc: cxx_modules=cpprequests
import httplib;      // cpp-httplib.pc: cxx_modules=httplib
#include <sqlite3.h> // auto_link = auto
```

### Fachadas de módulos para bibliotecas existentes (experimental)

`cxx_make_module` gera uma interface de módulo nomeado (`.cppm`) para uma
biblioteca C/C++ instalada que não tem módulo próprio. É uma ferramenta
separada: o `cxx_execute` não a chama. Publicada com `--publish`, a fachada vai
para o registro, que está no caminho de busca de módulos. Depois disso,
`import nome;` funciona sem flags, desde que a ferramenta encontre uma
variante compatível (o pacote `<pkg>-modules` fornece as flags e bibliotecas).

```sh
cxx_make_module /opt/xlnt --output out/        # prefixo com lib/pkgconfig/xlnt.pc
cxx_make_module --package=libcurl --print      # pacote pkg-config do sistema
cxx_make_module /opt/xlnt --publish            # registro persistente
cxx_make_module --inspect /opt/xlnt            # só a descoberta, em JSON
```

**Como a interface é feita**

- A interface inclui os headers no global module fragment e reexporta os
  nomes com `export namespace ns { using ::ns::nome; }`, a mesma estratégia
  do módulo `std` da libc++. As declarações continuam anexadas ao módulo
  global. O objetivo é preservar as entidades originais e compartilhar a
  implementação entre consumidores de headers e módulos. Templates, CTAD,
  ADL e friends ocultos têm cobertura experimental, com limitações de API e
  compilador; não há garantia de equivalência integral com `#include`.
- Os nomes vêm do AST do Clang (`-ast-dump=json`, sem corpos de função), lido
  em streaming enquanto o compilador escreve. Esse dump passa de 100 níveis de
  profundidade. Quase todo o seu volume é do `std` e das dependências, que por
  padrão vêm de uma PCH e ficam fora dele (abaixo). Não há parser C++ baseado
  em regex, nem LLM, nem libclang. O Clang instalado é chamado como
  subprocesso.
- Pertence ao pacote o que está nos seus diretórios de include. Os flags são
  os de consumidor declarados nos metadados (`pkg-config --cflags/--libs`),
  nunca os flags privados de build da biblioteca. Nada é configurado ou
  compilado durante a descoberta.

**AST com prefixo pré-compilado (`--ast-pch`)**

O `-ast-dump` não escreve as declarações que vêm de uma PCH. Com
`--ast-pch=auto` (o padrão), os headers externos que o pacote inclui vão para
uma PCH, e o dump fica com pouco mais que o pacote. No CppRequests, ele cai de
898 MB para 4,5 MB, e a geração inteira de 2,4 s para 0,8 s (resultados em
`benchmarks/RESULTS.md`).

- **O que vai para a PCH.** Os headers externos que o pacote (ou a unidade)
  inclui diretamente, na ordem e com a grafia originais. Uma passagem do
  pré-processador (`clang -E`) dá essa lista.
- **O que fica no lugar:**
  - um include dentro de chaves (namespace, `extern "C"`, classe);
  - um include depois de um `#pragma` do pacote como `pack` ou `visibility`;
  - um header externo que inclui um header do pacote;
  - os headers que declaram os nomes de `--export-dependency`. Eles são
    achados pelo texto e, para nomes formados por macro, por um dump
    filtrado através da PCH. O resultado fica guardado como dica.
- **Verificação do pré-processamento.** A unidade é pré-processada de novo
  com esses headers primeiro. Arquivo por arquivo, os tokens têm de ser os da
  unidade original, só com as linhas desses headers movidas. Essa comparação
  busca detectar, entre outros efeitos:
  - macros nos dois sentidos: o pacote configura a dependência antes de
    incluí-la, ou testa uma macro que a dependência só define depois;
  - `__COUNTER__` e `__has_include`.

  Um header cujo efeito mudaria fica no lugar e a comparação se repete. O
  suspeito é o header movido que define uma macro citada no arquivo onde a
  diferença aparece. Headers relidos sem include guard, como o
  `<bits/version.h>` da libstdc++, não impedem necessariamente a otimização.
- **A PCH é a do `cxx_execute`.** Ela é construída com os mesmos flags,
  validada pelo conteúdo de cada header lido e reusada enquanto nada muda. O
  manifesto também confere que ela leu exatamente os headers esperados. Uma
  dependência alterada reconstrói a PCH.
- **Fallback.** Quando as verificações falham ou algo não pode ser verificado,
  por exemplo uma using-declaration de um nome pré-compilado que o pacote
  também exporta, o dump é o da unidade inteira e o motivo aparece no
  resumo e em `generation.json` (`ast.fallback`).
- **Modos:** `on` falha em vez de usar o fallback, `off` desliga a PCH, e
  `verify` compara a interface, exclusões, cobertura e notas quando ambos os
  caminhos são aplicáveis. Se o prefixo não puder ser usado, `verify` pode
  seguir somente pelo dump convencional; confira o relatório.
  `generation.json` registra os headers pré-compilados, os que ficaram e
  por quê, e o tempo de cada etapa.
- **Só para ler o AST.** A interface gerada e a validação não usam a PCH.
- **Limite da verificação.** A igualdade dos tokens por arquivo não garante
  igualdade semântica: antecipar declarações pode alterar lookup, resolução
  de overloads e tipos deduzidos. A comparação de fachadas também não é uma
  prova de equivalência de toda a AST nem de toda a API. Em caso de dúvida,
  use `--ast-pch=off` e valide os consumidores reais.

**O que é exportado**

- **Exportado:** classes, enums (e os enumeradores sem escopo), funções e
  overloads, operadores e literais, templates de classe, função, alias e
  variável, concepts, typedefs, variáveis `inline` ou `extern`, namespaces
  inline e funções `extern "C"`. Também as using-declarations do próprio
  pacote e as using-directives, expandidas nome a nome, porque uma
  using-directive não pode ser exportada.
- **Não exportado, com o motivo no relatório:**
  - linkage interno: `static`, namespace anônimo, `const` não `inline` em
    escopo de namespace;
  - namespaces de implementação (`detail`, `internal`, `impl`, e sufixos como
    `CurlDetail`; mais com `--private-namespace`);
  - identificadores reservados;
  - declarações de namespaces que o pacote não define, como a forward
    declaration de `xml::parser` no xlnt;
  - namespace aliases;
  - nomes das dependências e do `std`.
- **Cobertos sem using-declaration própria:** especializações, deduction
  guides e definições out-of-line.
- **Tipos de dependências:** `--export-dependency=nlohmann::json` reexporta
  explicitamente um tipo de dependência que aparece nas assinaturas.
- **Macros:** módulos nomeados não exportam macros; quem precisa delas inclui
  os headers.
- **Overrides:** `--module`, `--header`, `--prelude`, `--namespace`,
  `--exclude`, `--cflag` e `--lib`.

**Validação**

- Com cada compilador, a validação compila a interface e um importador que
  nomeia cada nome exportado onde ele é exportado. Um nome ausente ou
  inutilizável falha aqui, e não só quando a BMI compila. Depois ela linka e
  executa um programa com uma TU que inclui os headers e outra que importa o
  módulo. No Clang, também compila headers e `import` na mesma TU.
- O Clang usado para o AST é obrigatório. O GCC 14+, quando instalado, é
  informativo: o resultado vai para `generation.json`, a não ser que se passe
  `--require-all`.
- O GCC 14 não deduz argumentos de class template através de um class
  template redeclarado em outro namespace. Esses nomes ficam sob
  `#if !defined(__GNUC__) || defined(__clang__) || __GNUC__ >= 15`; o
  namespace de origem continua exportando-os.

**Arquivos e publicação**

- **Arquivos gerados:**
  - `modules/<módulo>.cppm`;
  - `<pkg>.modules.json`, no formato do `libc++.modules.json` com a extensão
    `_cxx_execute`;
  - `pkgconfig/<pkg>-modules.pc`;
  - `generation.json`, com proveniência, opções, entradas com SHA-256,
    compilador, estatísticas do AST, exportações, exclusões e o relatório de
    validação.
- **O `.pc` complementar.** Segue a convenção do CppRequests
  (`cxx_modules_manifest`, `cxx_module_dir`, `cxx_modules`,
  `cxx_module_<nome>`) e declara `Requires: <pkg> = <versão>`. Os `.pc`
  originais não mudam. Para uma biblioteca compartilhada num prefixo fora dos
  diretórios do linker, ele acrescenta `-Wl,-rpath,<libdir>`.
- **Nada de BMIs.** Nenhuma BMI é distribuída: cada consumidor compila a
  interface com o próprio compilador e os próprios flags.
- **Registro.** `--publish` publica em
  `$XDG_DATA_HOME/cxx_execute/packages/<pkg>` (sem a variável,
  `~/.local/share/cxx_execute/packages`), em diretórios privados.
- **Publicação atômica.** A geração é montada num diretório de staging e
  trocada com a anterior por `renameat2(RENAME_EXCHANGE)`, sob um lock por
  pacote. Uma geração interrompida, que falha ou cuja validação falha não
  substitui um pacote válido, e `--publish` exige validação.
- **Recusas.**
  - Um pacote que já anuncia módulos (variáveis `cxx_modules` ou um manifesto,
    como o CppRequests) é recusado sem `--force`.
  - Vários `.pc` sob um mesmo prefixo pedem `--package`.

**Comparação com um módulo existente**

`--compare=ref.cppm` lê o AST da interface de referência, um módulo escrito à
mão. O conjunto exportado são as using-declarations e declarações dentro de
`export` escritas nela. A ferramenta compara esse conjunto com o da fachada,
nome qualificado por nome qualificado, e relata as diferenças em stderr e em
`generation.json`. A comparação é informativa: as diferenças não fazem a
geração falhar.

No CppRequests, sem opções, a fachada cobre 162 dos 168 nomes do módulo
manual. Os 6 restantes são nomes de dependências (`CURL*`, `curl_off_t`,
`nlohmann::json`). Com `--export-dependency` para eles, os conjuntos ficam
iguais (168 = 168).

**Testes com bibliotecas reais (opcionais)**

`tests/make_module_integration.cpp` roda os casos abaixo quando as variáveis
apontam para as bibliotecas; sem elas, os casos são pulados.

- **`CXX_MAKE_MODULE_XLNT_SOURCE`** (árvore do xlnt): `--build-install`,
  publicação, e um consumidor que cria, grava e relê XLSX só via `import
  xlnt`.
- **`CXX_MAKE_MODULE_CPPREQUESTS_PREFIX`** (CppRequests instalado com seu
  módulo): geração com `--compare` contra o módulo manual, sem diferença de
  nomes.

**Operações explícitas com CMake**

A descoberta não configura nem compila nada. Uma árvore de fontes sem
instalação é só listada (`compile_commands.json` e replies da CMake File API
existentes), e o erro sugere as opções abaixo.

- **`--cmake-package=Nome [PREFIXO]`.** Avalia `find_package(Nome CONFIG)`
  num projeto consumidor descartável e usa os `INTERFACE_*` do target
  importado: o que um consumidor recebe, transitivamente, sem os flags
  privados da biblioteca. Com mais de um target no namespace do pacote,
  escolha um com `--cmake-target`.
- **`--build-install`.** Configura, compila e instala a árvore CMake `PATH`
  fora dela, num prefixo privado do registro
  (`packages/.prefix/<nome>-<chave>`).
  - A chave inclui uma impressão da árvore (caminho, tamanho e mtime de cada
    arquivo, sem `.git` e diretórios de build), o compilador
    (`--build-compiler`), o padrão e os `--cmake-arg`.
  - A mesma chave reaproveita a instalação.
  - O gerador configura a compilação fora da árvore de fontes e apaga o
    diretório de build no fim (`--keep-build` o mantém). O próprio projeto
    CMake pode ter efeitos adicionais, portanto use apenas fontes confiáveis.

O `.pc` complementar declara `Requires:` do pacote original quando o
`pkg-config` do consumidor o encontra sem diretórios extras. Num prefixo
privado, ele traz os próprios `Cflags`/`Libs`, com rpath.

```sh
cxx_make_module ~/src/xlnt --build-install --build-compiler=clang++ \
    --compiler=clang++ --std=c++23 \
    --cmake-arg=-DXLNT_CXX_LANG=23 --cmake-arg=-DTESTS=OFF --publish
cxx_execute modules find xlnt
cxx_execute --compiler clang++ sheet.cpp  # import xlnt; no script
```

**Limitações conhecidas desta etapa**

- **Geração explícita.** A descoberta do registro já é automática, mas o
  gerador é chamado separadamente; um `import` nunca dispara geração ou
  instalação de bibliotecas por conta própria.
- **Headers por convenção de nome.** Num diretório de include compartilhado
  (`/usr/include`), os headers do pacote são os nomeados como ele.
- **Variantes e instalações antigas.** A publicação usa um diretório por
  pacote, substituindo a fachada anterior. As instalações privadas de
  versões anteriores da árvore não são removidas automaticamente. Não há
  seleção completa de variantes por ABI ou perfil de gerenciador de pacotes.
- **Reutilização da instalação privada.** A chave usa os metadados da árvore
  e os argumentos de configuração, não caracteriza integralmente o ambiente
  de build ou a identidade de todos os insumos externos.

### Banco de compilação

`compile_commands = true` escreve `.cxxexecute/compile_commands.json` com os
comandos reais de cada unidade (fonte original, não a cópia interna), após
cada build, só se o conteúdo mudou. Cada script tem seu registro
(`.cxxexecute/scripts/<chave>.commands`, a última configuração com que rodou),
e o banco é a união dos registros: executar um script não apaga as entradas
dos outros, e o registro de um script removido sai na próxima reescrita. Com
módulos no GCC, o `-fmodule-mapper` do banco aponta para uma cópia persistente
(`scripts/<chave>-<n>.map`) que nomeia as interfaces armazenadas, não para o
mapper temporário do build. Um hit direto não reescreve o banco; se o registro
do script ou o banco foi apagado, o binário em cache não é usado e o build o
escreve de novo. Para o
clangd, use `--compile-commands-dir=.cxxexecute` ou, num `.clangd`,
`CompileFlags: {CompilationDatabase: .cxxexecute}`. O launcher compila o script
a partir de uma cópia sem a linha `#!` (com `#line` apontando para o
original); o clangd lê o arquivo original e pode marcar essa linha como erro.

## Métricas, testes e benchmarks

`--verbose` explica HIT/MISS/BYPASS. `--timings` mede configuração, identificação
do compilador, lookup, PCH, compilação + link, publicação e tempo do launcher
até `exec`. Tudo vai para stderr. Como o processo é substituído, não há medição
da duração do programa nem divisão fictícia entre compilação e link. O total
também inclui a captura prévia dos diretórios de busca e outros custos de
coordenação; as etapas exibidas não são uma decomposição exaustiva do total.
A varredura aparece dividida em `Dependency scan / stored results` (busca e
validação dos resultados armazenados) e `Dependency scan / scanners and
recording` (scanners e registro do que observaram), seguidas de `Module graph`
e `Build planning`.

`--metrics` acrescenta linhas `Metric ...` com contadores e tempos acumulados
(somados entre threads): subprocessos e o tempo esperando por eles (dos quais,
scanners e a identificação do scanner), o tempo próprio do launcher (até o
`exec`, sem essas esperas), arquivos e bytes com hash, lookups positivos e
negativos, diretórios enumerados (só a varredura de fallback), entradas do
cache inspecionadas pela limpeza, manifests validados e serializados, parse de
P1689 e de depfiles, e artefatos reutilizados e publicados. Desligadas, as
métricas não medem nada: cada ponto custa uma leitura atômica.

`--time-trace` pede ao compilador o perfil de cada unidade que a execução
compila (com `--rebuild`, de todas). No Clang é um `-ftime-trace` (trace do
Chrome, aberto em `chrome://tracing` ou no Perfetto) guardado em
`~/.cache/cxx_execute/profiles/<script>/`; `--verbose` mostra o caminho, o
próximo perfil da mesma unidade o substitui e `cache clean` os remove. No GCC
é o `-ftime-report`, no stderr. A opção não entra em nenhuma chave de cache:
perfilar não muda o que é compilado.

```bash
cxx_execute benchmarks/benchmark.cpp build/cxx_execute --profiles base
cxx_execute benchmarks/benchmark.cpp build/cxx_execute \
  --profiles O2,pipe,lld --scenarios no_pch,prepared_pch \
  --output benchmarks/flags-results.json
```

O CTest executa `tests/integration.cpp` com o launcher recém-compilado e um
cache dentro do diretório de build. Execute os scripts a partir da raiz do
repositório, usada também pelo CTest, para resolver os diretórios de include
de suas configurações. Eles também aceitam execução direta pelo shebang,
com `build/` no `PATH`:

```bash
./tests/integration.cpp build/cxx_execute
./benchmarks/profile_cache.cpp build/cxx_execute --samples 30 \
  --output /tmp/cxx-profile-direct
```

O perfil de cache requer `strace` e `gzip`; execute-o no NativeLab quando o
ambiente restringir `ptrace`. O teste de integração de tracing informa SKIP
quando `strace` ou `ptrace` não estão disponíveis. As configurações adjacentes
dos scripts ativam a validação dos headers compartilhados em `tools/` e
`benchmarks/`, para que mudanças nesses helpers invalidem o cache dos scripts.

O harness usa três aquecimentos e vinte amostras por padrão. Mede até o primeiro
marcador de `main` por pipe privado, incluindo escalonamento do sistema, e salva
amostras, mediana, p95, versões, comandos e tamanhos em JSON. O cenário `cold`
limpa somente o cache da ferramenta; não limpa o page cache do Linux. Executar benchmarks
sem builds/testes concorrentes. Não se presume que PCH, `-pipe` ou lld sejam
sempre mais rápidos. Veja os [resultados locais medidos](benchmarks/RESULTS.md),
com dados brutos por cenário. Na medição original com validação externa, o cache
hit ficou perto de 30 ms; a PCH ampla foi mais lenta que compilar sem PCH.
O hit direto e a PCH desativada são agora os padrões. Os benchmarks que comparam
PCH habilitam `--pch-default` explicitamente. Na comparação atual com o mesmo
launcher, o hit direto ficou perto de 2 ms até `main`, contra 29–31 ms com
validação externa. Veja os dados e as condições em benchmarks/RESULTS.md.

`benchmarks/scripting_benchmark.cpp` mede o uso como script com fixtures
geradas num diretório temporário próprio: um script isolado (`source`, `strict`
e rastreamento; frio, morno, edição, header editado, hit e o mesmo script numa
pasta nova), 100 e 1000 scripts independentes na mesma pasta (com um vizinho
salvo por rename), 1k–100k diretórios irrelevantes ao lado do script, um
repositório (`.git`, `build/`, dependências vendorizadas, header local e
externo), scripts que compartilham um módulo e `import std`. Cada amostra é o
tempo de uma invocação completa; as etapas de `--timings` de cada amostra e os
contadores de `--metrics` de uma execução extra vão para o JSON, com mediana e
p95. `--baseline` intercala outro launcher amostra a amostra.

```bash
cxx_execute benchmarks/scripting_benchmark.cpp build-release/cxx_execute \
  --samples 10 --baseline /caminho/do/launcher-anterior \
  --std-clang /caminho/do/clang++ --output benchmarks/scripting-results.json
```

Cada launcher usa um cache próprio (launchers do mesmo formato compartilham
chaves), a ordem entre eles alterna a cada amostra e uma edição acontece uma vez
por amostra, antes de todos. Os resultados estão em benchmarks/RESULTS.md.

A suíte usa GCC/Clang reais, cache e configuração isolados. Inclui invalidação,
PCH, concorrência, stdin, argumentos, sinais, caminhos especiais, bibliotecas,
configuração inválida e artefatos corrompidos. Quando disponível, strace verifica
que cache hit não inicia compilador. Testes não disponíveis são explicitamente
marcados, sem simular resultados.

O CTest também executa `scan_tests` (P1689 nas grafias do GCC e do Clang,
papéis do depfile, problemas do grafo, registros e JSON) e
`tests/scan_integration.cpp`. Este último cobre includes convencionais,
invalidação, PCH, `#embed`, módulos e seus problemas, pacotes locais
determinísticos (um `PKG_CONFIG_PATH` e um banco dpkg privados, com bibliotecas
estática e dinâmica construídas no teste) e as bibliotecas instaladas (libcurl,
SQLite, zlib, libxml2, OpenSSL, fmt, nlohmann/json e GLM; ausentes viram SKIP
com o motivo). Com `GLM_INCLUDE_DIR` apontando para uma árvore de fontes do GLM
(o diretório que contém `glm/glm.hpp`), um caso testa essa cópia como pacote
header-only. Sem `.pc`, nenhum pacote a possui e a resolução não adivinha; com
um `.pc` privado, a resolução é confiável, sem flags de link. O `##` de
`detail/setup.hpp` não forma nenhum nome de relógio ou de consulta, então a
varredura é completa e a execução é armazenada em cache. `benchmarks/scan_benchmark.cpp` mede varreduras e resoluções.

`tests/config_integration.cpp` cobre as camadas de configuração e as operações
`--dump-config`/`--save-config`/`--edit-config`/`--unset-config`/
`--clear-config`: precedência em execução (global → local → script → ambiente
→ CLI), ausência de busca em ancestrais, scripts independentes na mesma pasta,
criação e atualização com preservação de comentários e chaves, round-trip de
cada camada, de todas as chaves e de listas vazias, remoção de overrides,
`--pch-default` explícito, precedência de `module_paths`, caminhos relativos,
políticas automáticas, ambiente só em comentários, recusas explícitas,
executáveis já em cache diante da criação, edição e remoção de `.cxx.conf`
(inclusive no modo `exists` e sem subprocessos no hit), saves concorrentes sem
perda de atualizações, validação e publicação atômica (permissões, symlink,
diretório sem escrita) e que nenhuma operação administrativa executa
compilador, scanner ou `pkg-config`.

`tests/build_integration.cpp` cobre as políticas de build: validação das
combinações; rastreamento desligado (plano tradicional, sem store) e ligado;
pacotes explícitos e auto-link com pacotes locais determinísticos e com libcurl
e SQLite do sistema; várias unidades com reuso por unidade; módulos com
partições, unidade de implementação e cadeia (mudanças só de implementação e
de interface); `import std` com libc++; falhas de link e de compilação;
objetos adulterados, store e binário removidos; execuções concorrentes do mesmo
projeto e de projetos diferentes; limpeza do workspace; strace do hit direto;
argumentos, stdio e sinais; banco de compilação; uma matriz de políticas,
modos de cache e stores; e interrupção sem publicação. Com
`CXX_EXECUTE_REQUIRE_SCANNERS=1` (usado na CI) a ausência de GCC 14 ou de um
clang-scan-deps compatível é erro, não SKIP.

`tests/module_discovery_integration.cpp` cobre a descoberta de módulos com
pacotes construídos no próprio teste (pkg-config e dados XDG isolados):

- interfaces locais por nome (cadeias, partições, `.ixx`/`.mpp`, scripts
  vizinhos quebrados nunca compilados);
- nomes confirmados pela varredura, e manifestos com outro nome de arquivo e
  unidades de implementação;
- a precedência de cada fonte do caminho de busca, e o sombreamento percebido
  num hit `source`;
- pacotes relocáveis cujo módulo não é o nome do pacote;
- `auto_link = off`;
- invalidação dos índices: provedor que aparece depois, `.pc` alterado sem
  mudar o mtime do diretório, `modules refresh`;
- módulos transitivos entre pacotes, ambiguidade decidida por `--package` e
  ciclos;
- BMIs pré-compiladas (usadas, e rejeitadas quando ilegíveis);
- opt-outs, reuso entre scripts, primeiras execuções paralelas e o comando
  `modules`.

`tests/module_real_libraries.cpp` usa bibliotecas reais, cada caso com SKIP
quando a entrada falta:

- cpprequests e cpprequests.poco (Clang), cpprequests com GCC 14, e
  `import std` com cpprequests e libc++;
- cpp-httplib, com a interface do próprio upstream, um `.pc` adaptador e
  OpenSSL;
- `import std; import httplib; import cpprequests; #include <sqlite3.h>` com
  Clang e libc++, sem flags;
- dotenv-cpp, por uma fachada do `cxx_make_module` no registro;
- sqlite3, libcurl e OpenSSL por auto-link.

`tools/real_library_prefixes.sh` constrói os prefixos a partir dos checkouts
e imprime as variáveis.

O histórico de validação anterior está em
[tests/validation.json](tests/validation.json). Para resultados mais recentes,
consulte os [workflows de CI](https://github.com/Fabio3rs/cxx_execute/actions)
e [benchmarks/RESULTS.md](benchmarks/RESULTS.md). As suites incluem testes
unitários, subprocessos, varredura, builds, descoberta e geração de módulos.
Casos com bibliotecas reais podem ser pulados quando os insumos não estão
presentes; aprovação da CI não demonstra cobertura de todas as variantes.

### Resultados experimentais de desempenho

No ambiente de referência do projeto (GCC 14 e Clang 23.1.2 instalado com o
llvmup), os benchmarks de
descoberta registram hits diretos tipicamente de 2–3 ms, sem processos de
compilação ou buscas de módulos. O primeiro build é substancialmente mais
caro. O rastreamento de lookups evitou o custo da varredura recursiva em
fixtures com até 100.000 diretórios irrelevantes (há fallback conservador).

No experimento de AST/PCH com Clang 23, cinco amostras e PCH reutilizada:

| Biblioteca | AST com `skip-function-bodies` | AST com PCH + `skip-function-bodies` | Tempo sem PCH | Tempo com PCH reutilizada |
|---|---:|---:|---:|---:|
| xlnt | 471 MB | 31 MB | 1,60 s | 0,60 s |
| CppRequests | 898 MB | 4,5 MB | 2,39 s | 0,77 s |

Os resultados dependem do ambiente, dos headers, das variantes do pacote e dos
nomes reexportados. A comparação com o módulo manual do CppRequests obteve
168/168 nomes com os mesmos filtros; isso não comprova equivalência integral
da API. Consulte [os resultados e a metodologia](benchmarks/RESULTS.md) e
`benchmarks/ast-pch-results.json` para reproduzir as medições.

## Organização e limites

| Subsistema | Arquivos principais |
|---|---|
| CLI, opções e coordenação | `config.cpp`, `config_ops.cpp`, `runner.cpp` |
| Toolchain e subprocessos | `toolchain.cpp`, `flags.cpp`, `process.cpp` |
| PCH, cache, manifests e lookups | `pch.cpp`, `cache.cpp`, `artifact_store.cpp`, `dependency.cpp`, `lookup.cpp` |
| Varredura, pacotes e grafo | `scan.cpp`, `graph.cpp`, `packages.cpp`, `dpkg_index.cpp` |
| Builds incrementais e módulos | `build.cpp`, `module_resolver.cpp`, `module_manifest.cpp`, `modules_cli.cpp` |
| Geração de fachadas | `clang_ast.cpp`, `ast_prefix.cpp`, `project_inspect.cpp`, `module_facade.cpp`, `make_module.cpp` |

Os arquivos acima estão em `src/`. Esta arquitetura continua experimental.
Header units e `import std` no GCC 14 não são suportados. O suporte a named
modules depende do compilador e da configuração da biblioteca padrão. O GCC 14
possui limitações conhecidas com cpprequests + nlohmann/json e cpp-httplib.
Não há build de módulos sem rastreamento. O auto-link pode ser inconclusivo ou
ambíguo quando faltam metadados. Não há garantia de detecção de todas as
incompatibilidades de ABI. Use `--cache=strict` ou `--rebuild` de acordo com o
contrato de cache e a alteração realizada; uma PCH grande pode custar mais que
uma compilação simples.

Não implementa REPL, daemon, cache remoto, sandbox ou outros sistemas
operacionais. A integração com Conan, a gestão de múltiplas variantes de
fachadas e a integração do gerador ao CLI são possíveis evoluções, ainda não
disponíveis. A prioridade continua sendo pesquisa, uso pessoal e correção do
cache, não estabilidade de produto.

## Licença

O código próprio do projeto é disponibilizado sob a [MIT License](LICENSE).
O código de terceiros conserva suas licenças e avisos originais, incluindo
[PicoSHA2](third_party/picosha2/LICENSE). A licença permissiva não implica
adequação do software experimental a uso em produção.
