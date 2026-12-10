# Descoberta automática de módulos e dependências

Com a toolchain escolhida uma vez (por exemplo, Clang com libc++ na
configuração global), um script como este roda com `chmod +x teste.cpp;
./teste.cpp`, sem `--modules`, `--source`, `--package`, flags de include ou de
link e sem caminhos de BMI:

```cpp
#!/usr/bin/env -S cxx_execute
import std;
import database;     // database.cppm ao lado do script
import cpprequests;  // pacote instalado com metadados de módulo
import httplib;      // o módulo não tem o nome do pacote (cpp-httplib)
#include <sqlite3.h> // ligado por auto_link = auto
```

O launcher orquestra e não analisa C++. Quem diz o que um script importa é o
scanner do compilador (P1689 no GCC, `clang-scan-deps` no Clang). Quem diz
onde está cada módulo são os metadados instalados (pkg-config, manifestos,
convenção de nomes) e os caminhos configurados. Quem lê as interfaces é o
compilador, com a busca nativa dele. O launcher não varre diretórios
recursivamente, não compila os `.cpp` de uma pasta, não chama o CMake por
script, não baixa nem instala nada e nunca troca o compilador, a biblioteca
padrão ou a ABI.

## Como um `import` é resolvido

1. A varredura do script (com cache) lista os módulos importados.
2. Para cada módulo sem provedor entre as unidades do programa, o resolvedor
   procura um provedor, na ordem da seção seguinte. O primeiro nível que tem
   um provedor ganha; os de nível menor ficam como "shadowed" (aparecem em
   `modules find`).
3. As interfaces encontradas, as unidades de implementação delas e os pacotes
   que exigem entram no programa. Tudo o que foi acrescentado é varrido, e os
   imports novos são resolvidos do mesmo jeito. Isso se repete até nada mudar.
   Não há limite de profundidade: a parada vem de conjuntos de visitados e da
   detecção de estado repetido.
4. Uma interface achada pelo nome do arquivo precisa declarar o módulo:
   `other.cppm` com `export module something_else;` é rejeitada, com a
   declaração no diagnóstico, e a busca continua abaixo dela. Um arquivo
   apontado por metadados de pacote que declara outro módulo é erro do pacote.
5. O grafo é validado (provedores duplicados, ciclos, partições), ordenado e
   construído como sempre: BMIs no store, compilação paralela, link e
   execução.

Um import sem provedor é um erro que lista o que foi consultado e o que foi
rejeitado:

```text
cxx_execute: modules cannot be built:
  missing-provider: import utils (in teste.cpp): no provider found
    searched:
      script directory (script): /home/u/scripts
      module path (default): /home/u/.local/share/cxx/modules
      ...
      pkg-config (cxx_modules variables)
      toolchain library directory: /usr/lib/gcc/x86_64-linux-gnu/14/
  hint: put the interface beside the script (<name>.cppm), ...
```

## Caminho de busca (precedência)

| Ordem | Origem | Rótulo | Tipo |
|---|---|---|---|
| 1 | diretório do script (sem script, o diretório atual) | `script` | projeto |
| 2 | `--module-path DIR` (repetível, na ordem dada) | `cli` | projeto |
| 3 | `CXX_MODULE_PATH` (separado por `:`) | `env` | projeto |
| 4 | `module_paths = [...]` no `script.cpp.cxx.conf` (relativo a ele) | `script-config` | projeto |
| 5 | `module_paths = [...]` no `.cxx.conf` do diretório do script (sem script, do diretório atual; relativo a ele) | `directory-config` | projeto |
| 6 | `module_paths = [...]` na configuração global (relativo a ela) | `config` | projeto |
| 7 | `$XDG_DATA_HOME/cxx/modules` | `default` | instalado |
| 8 | registro do `cxx_make_module` (`$XDG_DATA_HOME/cxx_execute/packages/*`) | `registry` | instalado |
| 9 | `$XDG_DATA_DIRS/cxx/modules` (padrão `/usr/local/share:/usr/share`) | `default` | instalado |
| 10 | pacotes pkg-config que declaram módulos | `pkg-config` | instalado |
| 11 | manifestos nos diretórios de biblioteca da toolchain | `toolchain` | instalado |
| 12 | BMIs pré-compiladas (`<nome>.pcm`, `<nome>.gcm`) nos diretórios acima | `prebuilt` | conforme o diretório |

- **Defaults:** `--no-default-module-paths` (ou `default_module_paths = false`)
  remove os níveis 6 a 8.
- **`std` e `std.*`:** vêm só da toolchain (manifesto da libc++). Nenhum
  diretório os sobrepõe.
- **Caminhos:** relativos são resolvidos contra quem os declarou (CLI e
  ambiente contra o diretório atual, configurações contra o arquivo).
  Duplicatas são removidas pelo caminho canônico, mantendo a primeira
  ocorrência. Diretórios ausentes não são erro: ficam em `modules paths` como
  `missing` e são observados, de modo que criá-los depois é percebido. Links
  simbólicos são seguidos.
- **Ambiguidade:** dentro de um diretório, um arquivo com o nome do módulo
  ganha dos manifestos. Entre pacotes pkg-config, vários pacotes que apontam a
  mesma interface (mesmo caminho canônico) são um só provedor. Interfaces
  diferentes para o mesmo módulo são erro (`ambiguous: several installed
  packages provide X`), resolvido com `--package=<pacote>` (ou `packages =
  [...]`).
- **Confiança:** interfaces e manifestos de diretórios graváveis por todos, ou
  de outro dono que não o usuário nem o root, são rejeitados com o motivo.
  Arquivos graváveis pelo grupo são aceitos. Os arquivos da toolchain (o
  manifesto da libc++) seguem a regra mais estrita de antes. Conteúdo de
  manifesto nunca é executado: só são lidos caminhos, nomes e as opções
  `-I`/`-isystem`/`-D`.

### Busca dentro de um diretório

Para `import a.b;`, o diretório é consultado por nome, sem listagem. Os
candidatos são `a.b.cppm`, `a.b.ccm`, `a.b.cxxm`, `a.b.c++m`, `a.b.ixx` e
`a.b.mpp`. Uma partição `a:p` corresponde a `a-p.<ext>` e é procurada
primeiro no diretório de quem a importa. Milhares de scripts num diretório
não custam nada: o launcher não lê os outros arquivos, e um `.cpp` com o nome
do módulo nunca vira unidade.

Quando o nome do módulo não é o nome do arquivo, ou quando há unidades de
implementação, um manifesto `*.modules.json` no diretório os declara. O
formato é o da libc++:

```json
{
  "version": 1, "revision": 1,
  "modules": [
    {"logical-name": "data.store", "source-path": "iface/store.cppm",
     "is-interface": true,
     "local-arguments": {
       "include-directories": ["../include"],
       "definitions": [{"name": "STORE_BASE", "value": "5"}]}},
    {"logical-name": "data.store", "source-path": "impl/store_impl.cpp",
     "is-interface": false}
  ]
}
```

- **Caminhos:** são relativos ao manifesto.
- **`is-interface: false`:** são unidades de implementação do módulo.
- **`local-arguments`:** `include-directories`, `system-include-directories`
  e `definitions` valem só para a interface.
- **Extensões de fornecedor:** objetos `_<fornecedor>` (como `_cpprequests` e
  `_cxx_execute`) podem trazer `"pkg-config"`, o pacote que dá as flags e as
  bibliotecas, e `"imports"`, informativo. O scanner sempre confirma as
  dependências reais.

Os índices desses diretórios ficam no cache (artefatos `module-index`) e são
validados pelo `DirRecord` do diretório e pelo `FileRecord` de cada
manifesto.

## Pacotes pkg-config (guia do produtor)

Um pacote declara seus módulos com variáveis no `.pc`. É a mesma convenção do
cpprequests:

```ini
prefix=${pcfiledir}/../..
cxx_modules_manifest=${libdir}/cpprequests.modules.json   # opcional
cxx_module_dir=${prefix}/share/cpprequests/modules
cxx_modules=cpprequests
cxx_module_cpprequests=${cxx_module_dir}/cpprequests.cppm
```

- **`cxx_modules`:** os módulos que o pacote fornece, separados por espaço.
- **`cxx_module_<nome>`:** a interface. O nome tem `.` e `:` trocados por
  `_`: `cxx_module_cpprequests_poco` para `cpprequests.poco`.
- **`cxx_modules_manifest`:** um manifesto no formato acima. Traz flags da
  interface, unidades de implementação e módulos extras, e cada módulo pode
  nomear o próprio pacote. É o caso de `cpprequests.poco` no manifesto do
  `cpprequests`, que aponta `cpprequests-poco`.
- **`${pcfiledir}`:** torna o pacote relocável. O índice resolve as variáveis
  com o próprio `pkg-config`.

O módulo não precisa ter o nome do pacote: `httplib` vem de `cpp-httplib.pc`
e `cpprequests.poco` de `cpprequests-poco.pc`. A ligação vem só dos metadados,
nunca do nome. As flags e as bibliotecas são as de consumidor do pacote
(`--cflags`/`--libs`, com `Requires`; `Requires.private` e `Libs.private`
com `--static`). Um pacote que distribui o objeto da própria interface (como
`libcpprequests-modules.a`) não deve colocá-lo em `Libs`: o launcher compila a
interface e ligar os dois define o inicializador do módulo duas vezes.

Um adaptador para uma biblioteca que já distribui a interface, mas não os
metadados, é só um `.pc`. O teste real usa este para o cpp-httplib, cuja
interface vem do próprio `generate_module.py`:

```ini
prefix=${pcfiledir}/../..
includedir=${prefix}/include
cxx_modules=httplib
cxx_module_httplib=${prefix}/share/cpp-httplib/modules/httplib.cppm

Name: cpp-httplib
Requires: openssl
Cflags: -I${includedir} -DCPPHTTPLIB_OPENSSL_SUPPORT
Libs: -pthread
```

Para uma biblioteca sem interface nenhuma (o dotenv-cpp, por exemplo),
`cxx_make_module <prefixo> --publish` gera uma fachada no registro, que já
está no caminho de busca. Depois disso, `import dotenv;` funciona sem flags.

Onde o pkg-config procura:

- **Ordem:** os diretórios de `PKG_CONFIG_PATH` vêm primeiro.
- **`PKG_CONFIG_LIBDIR`:** quando definido, substitui o caminho padrão do
  `pkg-config` (`pc_path`), como no próprio pkg-config. É o caso de sysroots e
  de builds cruzados. `PKG_CONFIG_SYSROOT_DIR` é aplicado pelo `pkg-config`.
- **Primeiro `.pc` ganha:** o primeiro `.pc` de cada nome é o que vale.
- **Sem subprocesso por `.pc`:** só os `.pc` cujo texto declara `cxx_modules=`
  ou `cxx_modules_manifest=` são expandidos pelo `pkg-config`, em paralelo. O
  resultado fica num índice persistente.
- **Validade do índice:** o índice é validado pelo binário do `pkg-config`,
  pelos diretórios e pelo `FileRecord` de cada `.pc`. Um `.pc` alterado sem
  mudar o mtime do diretório é percebido, e as variáveis `PKG_CONFIG_*` entram
  na chave.
- **dpkg:** não é usado para achar módulos.

## Projeto ou instalado

- **Projeto:** interfaces do diretório do script e dos caminhos configurados
  pelo usuário (níveis 1 a 5) são fontes do projeto. São compiladas com as
  flags do programa (incluindo o `-iquote` do diretório do script). O recibo
  do hit direto guarda os `FileRecord` delas e os candidatos ausentes de maior
  precedência. Assim, no modo `source`, editar a interface, ou criar um
  `pick.cppm` ao lado do script que passe a sombrear outro, é percebido sem
  consultar pacotes nem diretórios.
- **Instalado:** interfaces instaladas (níveis 6 a 10) são compiladas como
  pacotes, com as flags base da toolchain, as flags dos próprios pacotes, as
  flags "de linguagem" globais (`-pthread`, por exemplo) e as do manifesto.
  Não entram as flags do script nem os `-I`/`-D` de outros pacotes. Ficam no
  store global, então a BMI de `cpprequests` construída para um script é
  reutilizada por todos os outros com a mesma toolchain e as mesmas flags. Os
  headers delas são tratados como de sistema para os riscos de
  pré-processamento (um `__has_include` num header do dotenv não torna o
  programa não-cacheável). Avisos do compilador nelas são da biblioteca e só
  aparecem com `--verbose`.

## Contratos do cache

| Modo | O que um hit valida |
|---|---|
| `exists` | nada (o binário existe) |
| `source` (padrão) | o script, as unidades e os headers do projeto, as interfaces de projeto descobertas e os candidatos ausentes de maior precedência; não consulta pacotes, índices nem diretórios instalados |
| `strict` | tudo: toolchain, headers de sistema, pacotes, interfaces instaladas, BMIs pré-compiladas |
| `off` | sempre compila |

No modo `source`, mudar um pacote instalado (um `.pc`, uma interface em
`/usr/share`) só é percebido pelo próximo build (`--rebuild`, uma edição do
script) ou no modo `strict`. É o mesmo contrato dos headers de sistema.

A identidade de cada BMI e de cada objeto inclui a toolchain, as flags
efetivas da unidade, a biblioteca padrão e os digests das BMIs do fecho
transitivo. A identidade do programa inclui as políticas, o caminho de busca
ordenado quando configurado, os pacotes e as interfaces. Nada disso inclui o
caminho do script para interfaces instaladas.

## Integração com os compiladores

`cxx_execute modules capabilities` mostra o que foi sondado. As sondagens são
reais (compilam e importam um módulo de teste) e ficam no cache junto com a
identidade do compilador:

| Capacidade | Como é usada |
|---|---|
| `explicit_module_mapping` (Clang `-fmodule-file=M=P`) | toda interface construída do fonte |
| `prebuilt_module_paths` (Clang `-fprebuilt-module-path`) | BMIs pré-compiladas sem fonte |
| `module_mapper` (GCC `-fmodule-mapper`) | um mapper por unidade, com as BMIs do store e as pré-compiladas |
| `modules_driver` (Clang `-fmodules-driver`) | só sondado: o launcher mantém seus próprios artefatos persistentes e paralelos, que o driver não reaproveita entre scripts |
| `reduced_bmi` | `-fmodules-reduced-bmi` nas interfaces |
| `standard_library_manifest` | `import std` com a libc++ |

Flags `-fmodule*` passadas pelo usuário (`--cxxflag`) são opacas: o programa
deixa de ser cacheável, como antes. As geradas pelo launcher não têm esse
efeito.

## BMIs pré-compiladas e ABI

O launcher prefere sempre construir a partir da interface instalada: uma BMI
pertence a um build específico do compilador e às opções de linguagem dele.
Uma `.pcm`/`.gcm` só é usada quando o módulo não tem fonte em lugar nenhum.
Antes do uso, uma sondagem importa a BMI com o compilador e as flags do
programa. O resultado fica guardado por toolchain, flags e digest da BMI.
Uma BMI de outro Clang ou um arquivo corrompido é rejeitado com o motivo do
compilador, e a busca continua:

```text
rejected: pre/answer.pcm: this compiler cannot import it (built by another
compiler or with other options): ... module file 'pre/answer.pcm' uses a newer
format that cannot be read
```

As bibliotecas de uma BMI pré-compilada vêm dos metadados ou do usuário
(`--ldflag`). A libc++ e a libstdc++ não são compatíveis em ABI. Um pacote
compilado com uma não pode ser ligado a um programa que usa a outra, e o
launcher não tem como saber com qual o pacote foi feito. Use prefixos
separados (os testes reais usam `cpprequests` e `cpprequests-libcxx`). Um
programa ligado à libc++ de uma toolchain privada recebe um rpath para o
diretório dela, senão carregaria a libc++ mais antiga do sistema.

## auto_link

| Valor | Efeito |
|---|---|
| `auto` (padrão) | o build tenta sem procurar pacotes; se falha com símbolos indefinidos ou header ausente, liga o auto-link, resolve os pacotes dos headers incluídos e refaz o build só se achou algum pacote; deixa uma dica para o próximo build já começar com auto-link |
| `on` (`--auto-link`, `auto_link = true`) | sempre resolve os pacotes dos headers |
| `off` (`--no-auto-link`, `--auto-link=off`) | nunca acrescenta bibliotecas: um módulo que exige um pacote não selecionado é recusado, com a sugestão de `--package` |

As marcas de falha não dependem do idioma: `undefined reference` e `undefined
symbol`, e também `linker command failed` (Clang) e `collect2` (GCC), que não
são traduzidos, e a linha `| #include` que o GCC ecoa. Um falso positivo
custa uma consulta de pacotes. Se ela não acha nada, o erro original aparece,
com uma nota. Um header de vários `.pc` (`openssl/sha.h` em `openssl`,
`libssl` e `libcrypto`) é relatado como ambíguo, nunca escolhido por
adivinhação.

## Diagnóstico

```sh
cxx_execute modules paths                # caminho de busca, pkg-config, toolchain
cxx_execute modules capabilities         # o que o compilador suporta
cxx_execute modules find cpprequests     # provedor, sombreados, rejeitados, flags
cxx_execute --format=json modules find X # o mesmo em JSON
cxx_execute modules list                 # tudo o que os índices conhecem
cxx_execute modules refresh              # descarta os índices
cxx_execute --script s.cpp modules find database  # como o script s.cpp veria
```

Outras ferramentas:

- **`--verbose`:** mostra `Module X: <origem>` para cada provedor escolhido,
  as rejeições e o plano.
- **`--timings`:** mostra `Module providers: N ms`.
- **`--metrics`:** mostra `module providers: N searches in X ms, N indexes
  built, N pkg-config queries`.

## Problemas comuns

| Sintoma | Causa provável |
|---|---|
| `missing-provider` com o arquivo ao lado | o arquivo declara outro módulo (veja `rejected:`), ou a extensão não é uma das reconhecidas |
| `ambiguous: several installed packages provide X` | dois pacotes, duas interfaces: `--package=` escolhe |
| `auto_link is off: pass --package=...` | `auto_link = false` e o módulo vem de um pacote |
| módulo de pacote não encontrado | o `.pc` não está no `PKG_CONFIG_PATH`/`PKG_CONFIG_LIBDIR` efetivo (`modules paths` mostra) ou não declara `cxx_modules` |
| mudança num pacote ignorada | modo `source`: use `--rebuild` ou `--cache=strict` |
| `symbol lookup error` em `libc++` | programa ligado antes da correção do rpath: `--rebuild` |
| ICE do GCC 14 ao importar | bug do GCC 14 (nlohmann/json no GMF do cpprequests; o cpp-httplib não importa no GCC 14): use Clang ou GCC 15 |

## Limitações conhecidas

- O GCC 14 não importa o módulo do cpp-httplib ("failed to read compiled
  module cluster ... Bad file data", reproduzido sem o launcher). Também não
  importa o cpprequests com nlohmann/json (ICE documentado pelo cpprequests).
- Pacotes ligados por metadados não declaram a biblioteca padrão com que
  foram feitos: misturar libc++ e libstdc++ só aparece no link.
- No modo `source`, um provedor instalado novo ou alterado não é percebido
  por um hit direto (contrato do modo).
- Header units (`import <x>;`) continuam fora do escopo.
- `-fmodules-driver` só é sondado, nunca usado.
