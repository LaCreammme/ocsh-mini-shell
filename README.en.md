<div align="center">

<img src="assets/en/hero.svg" alt="ocsh. A Unix shell in C. Pipes, jobs, signals, scripts." width="100%"/>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

[Français](README.md) &nbsp;·&nbsp; **English**

<sub>
<a href="#overview">Overview</a> &nbsp;·&nbsp; <a href="#features">Features</a> &nbsp;·&nbsp; <a href="#under-the-hood">Under the hood</a> &nbsp;·&nbsp; <a href="#commands">Commands</a> &nbsp;·&nbsp; <a href="#install">Install</a> &nbsp;·&nbsp; <a href="#specifications">Specifications</a> &nbsp;·&nbsp; <a href="#team">Team</a>
</sub>

</div>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Overview

<h3 align="center">A shell launches other programs.<br/>This one, we wrote entirely ourselves.</h3>

<p align="center">
<code>ocsh</code> reads what you type, starts programs, connects them with pipes,<br/>
lets them run in the background and runs scripts.<br/>
All in C, directly on top of the Linux system calls.
</p>

<div align="center">
<img src="assets/demo.gif" alt="ocsh in action" width="88%"/>
</div>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Features

<p align="center">
  <img src="assets/en/bento.svg" alt="Pipes, background jobs, signals, scripts, readline. 1,700 lines of C, 6 of 6 milestones, 14 commands and aliases, 0 zombie processes." width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Under the hood

<p align="center">
  <img src="assets/ses_capot.svg" alt="ocsh session: pipe and jobs" width="100%"/>
</p>


From the typed line to `execvp`, here is the path.

```mermaid
%%{init: {'theme':'base','themeVariables':{'primaryColor':'#0f1a30','primaryBorderColor':'#22d3ee','primaryTextColor':'#e6edf3','lineColor':'#6366f1','secondaryColor':'#1a2744','tertiaryColor':'#0b1220','fontFamily':'-apple-system, Helvetica, Arial, sans-serif'}}}%%
flowchart LR
    A["⌨️ Typed line"] --> B["✂️ split<br/>words, quotes, $var, $(...)"]
    B --> C{"Built-in<br/>command?"}
    C -- yes --> D["Run inside the shell<br/>go, say, export…"]
    C -- no --> E{"Pipe -> ?"}
    E -- no --> F["fork"]
    E -- yes --> G["pipe + 2 × fork<br/>dup2 on the ends"]
    F --> H["redirections<br/>open + dup2"]
    G --> H
    H --> I["execvp"]
    I --> J["waitpid<br/>with “&”: give the prompt back"]
    D --> K(["🔁 New prompt"])
    J --> K
```

The principle of `a -> b`, step by step (animation):

<div align="center">
<img src="assets/en/pipe.svg" alt="Animation: fork, pipe and dup2 for list -> grep txt" width="95%"/>
</div>

<details>
<summary><b>Signals and background jobs</b></summary>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

- The shell **ignores `SIGINT`**: `Ctrl+C` interrupts the running command, not `ocsh`. Children restore the default behaviour right before `execvp`.
- Each external command gets **its own process group** (`setpgid`) and the terminal is handed to it with `tcsetpgrp`. So `Ctrl+C` only affects the foreground.
- `waitpid(..., WUNTRACED)` detects a command suspended with `Ctrl+Z`.
- Finished background jobs are reaped at once by a `SIGCHLD` handler (`waitpid(..., WNOHANG)`): **no zombies**, even while idle.
- `a -> b -> c` pipelines form one process group: `Ctrl+C`, `Ctrl+Z`, `&`, `jobs`, `fg` and `bg` apply to the whole pipeline.

</details>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Commands

<p align="center">
  <img src="assets/en/ses_commandes.svg" alt="All ocsh commands, in six cards" width="100%"/>
</p>


<p align="center">
  <img src="assets/en/ses_savoir.svg" alt="Good to know: go is a built-in, quotes, prompt, pipe and jobs example" width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Script mode


`ocsh` runs script files: `./ocsh script.ocsh`.

<p align="center">
  <img src="assets/en/ses_script.svg" alt="An ocsh script and what it prints" width="100%"/>
</p>

<details>
<summary><b>Copy the script</b></summary>

```bash
# script.ocsh
for x in a b c; do
  say $x
done

if test -f f.txt; then
  say exists
else
  say missing
fi

n=0
while test $n != 3; do
  say $n
  n=$(expr $n + 1)
done
```

</details>

> [!NOTE]
> The condition of an `if` or a `while` is a command: **return code 0 = true**.

A `.ocshrc` file (in the current directory, otherwise in `$HOME`) is read when interactive mode starts.

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Install


You need **Linux** or **WSL** (Ubuntu, Kali…), `gcc`, `make` and the `readline` library.

<p align="center">
  <img src="assets/en/ses_installer.svg" alt="Install, build, run: three steps" width="100%"/>
</p>

<details>
<summary><b>Copy the commands</b></summary>

```bash
sudo apt update
sudo apt install build-essential libreadline-dev

git clone https://github.com/LaCreammme/ocsh-mini-shell.git
cd ocsh-mini-shell/code
make
./ocsh
```

</details>

<p align="center">
  <img src="assets/en/ses_make.svg" alt="make, make simple, make clean. Readline tip. To quit: quit or Ctrl+D" width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Specifications


<p align="center">
  <img src="assets/en/ses_specs.svg" alt="ocsh technical specifications" width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Milestones


<p align="center">
  <img src="assets/en/ses_jalons.svg" alt="Timeline of the 6 milestones, all completed" width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Known limitations

<p align="center">
  <img src="assets/ses_limites.svg" alt="ocsh session: wildcards and arithmetic not handled" width="100%"/>
</p>


> [!WARNING]
> These points are not handled for now.

- No wildcards: `ls *.c` does not expand `*` (names must be given in full).
- No `$(( ))`: use `expr` to calculate.
- `#` comments must take up a whole line.

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Team


<p align="center">
  <img src="assets/en/equipe_head.svg" alt="The team behind ocsh. Operating Systems module, UIR" width="100%"/>
</p>

<p align="center">
<a href="https://github.com/LaCreammme"><img src="assets/member_rayane.svg" width="18%" alt="@LaCreammme"/></a> <a href="https://github.com/zaynab-cloud"><img src="assets/member_zaynab.svg" width="18%" alt="@zaynab-cloud"/></a> <a href="https://github.com/AKNOVAX"><img src="assets/member_abdessalam.svg" width="18%" alt="@AKNOVAX"/></a> <a href="https://github.com/Jihad-s"><img src="assets/member_jihad.svg" width="18%" alt="@Jihad-s"/></a> <a href="https://github.com/Adam-057"><img src="assets/member_adam.svg" width="18%" alt="@Adam-057"/></a>
</p>

<p align="center"><sub>Click a card to open the GitHub profile.</sub></p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

<div align="center">

<sub>Designed and written at UIR / ESIN.</sub>

</div>
