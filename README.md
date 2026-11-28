<div align="center">

<img src="assets/hero.svg" alt="ocsh. Un shell Unix en C. Pipes, jobs, signaux, scripts." width="100%"/>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

**Français** &nbsp;·&nbsp; [English](README.en.md)

<sub>
<a href="#aperçu">Aperçu</a> &nbsp;·&nbsp; <a href="#fonctionnalités">Fonctionnalités</a> &nbsp;·&nbsp; <a href="#sous-le-capot">Sous le capot</a> &nbsp;·&nbsp; <a href="#commandes">Commandes</a> &nbsp;·&nbsp; <a href="#installer">Installer</a> &nbsp;·&nbsp; <a href="#caractéristiques">Caractéristiques</a> &nbsp;·&nbsp; <a href="#équipe">Équipe</a>
</sub>

</div>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Aperçu

<h3 align="center">Un shell lance d’autres programmes.<br/>Celui-ci, on l’a écrit en entier.</h3>

<p align="center">
<code>ocsh</code> lit ce que tu tapes, démarre les programmes, les relie par des pipes,<br/>
les laisse tourner en arrière-plan et exécute des scripts.<br/>
Le tout en C, directement au-dessus des appels système Linux.
</p>

<div align="center">
<img src="assets/demo.gif" alt="ocsh en action" width="88%"/>
</div>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Fonctionnalités

<p align="center">
  <img src="assets/bento.svg" alt="Pipes, arrière-plan, signaux, scripts, readline. 1 700 lignes de C, 6 jalons sur 6, 14 commandes et alias, 0 processus zombie." width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Sous le capot

<p align="center">
  <img src="assets/ses_capot.svg" alt="Session ocsh : pipe et jobs" width="100%"/>
</p>


De la ligne tapée jusqu’à `execvp`, voici le trajet.

```mermaid
%%{init: {'theme':'base','themeVariables':{'primaryColor':'#0f1a30','primaryBorderColor':'#22d3ee','primaryTextColor':'#e6edf3','lineColor':'#6366f1','secondaryColor':'#1a2744','tertiaryColor':'#0b1220','fontFamily':'-apple-system, Helvetica, Arial, sans-serif'}}}%%
flowchart LR
    A["⌨️ Ligne tapée"] --> B["✂️ decouper<br/>mots, guillemets, $var, $(...)"]
    B --> C{"Commande<br/>intégrée ?"}
    C -- oui --> D["Exécution dans le shell<br/>go, say, export…"]
    C -- non --> E{"Pipe -> ?"}
    E -- non --> F["fork"]
    E -- oui --> G["pipe + 2 × fork<br/>dup2 sur les extrémités"]
    F --> H["redirections<br/>open + dup2"]
    G --> H
    H --> I["execvp"]
    I --> J["waitpid<br/>avec « & » : on rend le prompt"]
    D --> K(["🔁 Nouveau prompt"])
    J --> K
```

Le principe de `a -> b`, étape par étape (animation) :

<div align="center">
<img src="assets/pipe.svg" alt="Animation : fork, pipe et dup2 pour list -> grep txt" width="95%"/>
</div>

<details>
<summary><b>Signaux et tâches en arrière-plan</b></summary>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

- Le shell **ignore `SIGINT`** : `Ctrl+C` interrompt la commande en cours, pas `ocsh`. Les fils reprennent le comportement par défaut juste avant `execvp`.
- Chaque commande externe reçoit **son propre groupe de processus** (`setpgid`) et le terminal lui est confié avec `tcsetpgrp`. Le `Ctrl+C` ne touche donc que le premier plan.
- `waitpid(..., WUNTRACED)` détecte une commande suspendue par `Ctrl+Z`.
- Les tâches terminées en arrière-plan sont récoltées tout de suite par un gestionnaire `SIGCHLD` (`waitpid(..., WNOHANG)`) : **pas de zombies**, même sans rien taper.
- Les pipelines `a -> b -> c` forment un seul groupe de processus : `Ctrl+C`, `Ctrl+Z`, `&`, `jobs`, `fg` et `bg` s'appliquent à tout le pipeline.

</details>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Commandes

<p align="center">
  <img src="assets/ses_commandes.svg" alt="Toutes les commandes d’ocsh, en six cartes" width="100%"/>
</p>


<p align="center">
  <img src="assets/ses_savoir.svg" alt="À savoir : go est un builtin, guillemets, prompt, exemple de pipe et jobs" width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Mode script


`ocsh` exécute des fichiers : `./ocsh script.ocsh`.

<p align="center">
  <img src="assets/ses_script.svg" alt="Un script ocsh et ce qu’il affiche" width="100%"/>
</p>

<details>
<summary><b>Copier le script</b></summary>

```bash
# script.ocsh
for x in a b c; do
  say $x
done

if test -f f.txt; then
  say existe
else
  say absent
fi

n=0
while test $n != 3; do
  say $n
  n=$(expr $n + 1)
done
```

</details>

> [!NOTE]
> La condition d'un `if` ou d'un `while` est une commande : **code de retour 0 = vrai**.

Un fichier `.ocshrc` (dans le dossier courant, sinon dans `$HOME`) est lu au démarrage du mode interactif.

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Installer


Il faut **Linux** ou **WSL** (Ubuntu, Kali…), `gcc`, `make` et la bibliothèque `readline`.

<p align="center">
  <img src="assets/ses_installer.svg" alt="Installer, compiler, lancer : trois étapes" width="100%"/>
</p>

<details>
<summary><b>Copier les commandes</b></summary>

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
  <img src="assets/ses_make.svg" alt="make, make simple, make clean. Astuce readline. Pour quitter : quit ou Ctrl+D" width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Caractéristiques


<p align="center">
  <img src="assets/ses_specs.svg" alt="Fiche technique d’ocsh" width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Jalons


<p align="center">
  <img src="assets/ses_jalons.svg" alt="Frise des 6 jalons, tous terminés" width="100%"/>
</p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Limites connues

<p align="center">
  <img src="assets/ses_limites.svg" alt="Session ocsh : jokers et calcul non gérés" width="100%"/>
</p>


> [!WARNING]
> Ces points ne sont pas gérés pour l'instant.

- Pas de jokers : `ls *.c` ne développe pas `*` (les noms doivent être donnés en entier).
- Pas de `$(( ))` : utiliser `expr` pour calculer.
- Les commentaires `#` doivent occuper une ligne entière.

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

## Équipe


<p align="center">
  <img src="assets/equipe_head.svg" alt="L’équipe derrière ocsh. Module Systèmes d’exploitation, UIR" width="100%"/>
</p>

<p align="center">
<a href="https://github.com/LaCreammme"><img src="assets/member_rayane.svg" width="18%" alt="@LaCreammme"/></a> <a href="https://github.com/zaynab-cloud"><img src="assets/member_zaynab.svg" width="18%" alt="@zaynab-cloud"/></a> <a href="https://github.com/AKNOVAX"><img src="assets/member_abdessalam.svg" width="18%" alt="@AKNOVAX"/></a> <a href="https://github.com/Jihad-s"><img src="assets/member_jihad.svg" width="18%" alt="@Jihad-s"/></a> <a href="https://github.com/Adam-057"><img src="assets/member_adam.svg" width="18%" alt="@Adam-057"/></a>
</p>

<p align="center"><sub>Clique sur une carte pour ouvrir le profil GitHub.</sub></p>

<p align="center">
  <img src="assets/sep.svg" alt="" width="100%"/>
</p>

<div align="center">

<sub>Conçu et écrit à l’UIR / ESIN.</sub>

</div>
