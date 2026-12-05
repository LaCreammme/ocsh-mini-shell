/*
 * ocsh : mini-shell ecrit en C (module Systeme d'exploitation, UIR).
 *
 * Compilation (voir le Makefile) :
 *   make          avec readline : gcc -Wall -Wextra -DUSE_READLINE -o ocsh ocsh.c -lreadline
 *   make simple   sans readline : gcc -Wall -Wextra -o ocsh ocsh.c
 *
 * Utilisation :
 *   ./ocsh            mode interactif
 *   ./ocsh script     mode script (if / while / for)
 *
 * Plan du fichier :
 *   1. variables globales (variables du shell, jobs, historique)
 *   2. fonctions utilitaires (variables, lecture de ligne, $(...))
 *   3. decouper() : transforme une ligne en mots (guillemets, $var, $(...))
 *   4. jobs et commandes internes
 *   5. executer_pipeline() et executer_ligne() : alias, redirections, pipes a -> b -> c, & et fork/exec
 *   6. mode script : executer_bloc() (if, while, for)
 *   7. main() : .ocshrc, boucle principale, prompt
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#ifdef USE_READLINE
#include <readline/readline.h>
#include <readline/history.h>
#endif

/* Couleurs ANSI. PC() entoure un code de \001 et \002 : readline doit savoir qu'ils ne comptent pas dans la largeur du prompt.
 * COUL() n'emet la couleur que si la sortie est un terminal : jamais dans un fichier ni dans un pipe. */
#define C_RESET "\033[0m"
#define C_GRAS  "\033[1m"
#define C_GRIS  "\033[2m"
#define C_CYAN  "\033[1;36m"
#define C_BLEU  "\033[1;34m"
#define C_VERT  "\033[1;32m"
#define C_ROUGE "\033[1;31m"
#define C_JAUNE "\033[1;33m"
#ifdef USE_READLINE
#define PC(c) "\001" c "\002"
#else
#define PC(c) c
#endif
#define COUL(c) (isatty(STDOUT_FILENO) ? (c) : "")
char historique[100][1024];
int nb_hist = 0;
char tab_noms[32][64];
char tab_valeurs[32][256];
int nb_vars = 0;
int dernier_code = 0;
int dernier_pid_bg = 0;
int quitter_demande = 0;
int interactif = 0;
double duree_derniere = 0;
int a_marqueur = 0;
volatile sig_atomic_t interrompu = 0;
#define MAX_JOBS 32
int job_pid[MAX_JOBS];
int job_etat[MAX_JOBS];
char job_texte[MAX_JOBS][256];
int job_dernier[MAX_JOBS];                 /* pid de la derniere commande du job (son code devient $?) */
volatile sig_atomic_t job_fg[MAX_JOBS];    /* 1 si le job est attendu au premier plan (le handler n'y touche pas) */
volatile sig_atomic_t job_fini[MAX_JOBS];  /* 1 si tous les processus du job sont termines et recoltes */

void sur_sigint(int numero) {
    (void)numero;
    interrompu = 1;
}

/* SIGCHLD : recolte tout de suite, sans bloquer, les processus des jobs d'arriere-plan termines.
 * Ainsi aucun zombie ne reste, meme si on ne tape rien. L'affichage "Done" se fait au prompt suivant. */
void sur_sigchld(int numero) {
    (void)numero;
    int sauve = errno;
    for (int j = 0; j < MAX_JOBS; j++) {
        if (job_etat[j] != 1 || job_fg[j] || job_fini[j]) {
            continue;
        }
        int statut;
        pid_t r;
        /* -pgid : n'importe quel processus du groupe (tout le pipeline) ; hors terminal, le chef seul. */
        int cible = interactif ? -job_pid[j] : job_pid[j];
        while ((r = waitpid(cible, &statut, WNOHANG)) > 0) {
        }
        if (r == -1 && errno == ECHILD) {
            job_fini[j] = 1;
        }
    }
    errno = sauve;
}

int executer_ligne(char *ligne);
int executer_bloc(char **st, int debut, int fin);

/* Affiche un message d'erreur sur stderr (en rouge si c'est un terminal). */
void msg_erreur(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int couleur = isatty(STDERR_FILENO);
    if (couleur) {
        fputs(C_ROUGE, stderr);
    }
    vfprintf(stderr, format, args);
    if (couleur) {
        fputs(C_RESET, stderr);
    }
    va_end(args);
}

/* Comme perror, mais en rouge : "contexte: message du systeme". */
void erreur_sys(const char *contexte) {
    msg_erreur("%s: %s\n", contexte, strerror(errno));
}

/* Transforme le statut de waitpid en code de retour (128 + n si tue par le signal n). */
int code_de(int statut) {
    if (WIFEXITED(statut)) {
        return WEXITSTATUS(statut);
    }
    if (WIFSIGNALED(statut)) {
        return 128 + WTERMSIG(statut);
    }
    return 1;
}

/* Valeur d'une variable du shell, sinon de l'environnement, sinon NULL. */
char *lire_var(const char *nom) {
    for (int i = 0; i < nb_vars; i++) {
        if (strcmp(tab_noms[i], nom) == 0) {
            return tab_valeurs[i];
        }
    }
    return getenv(nom);
}

/* Cree ou modifie une variable (0 = succes, -1 = erreur). */
int definir_var(const char *nom, const char *valeur) {
    if (strlen(nom) >= 64 || strlen(valeur) >= 256) {
        msg_erreur("ocsh: nom ou valeur trop long\n");
        return -1;
    }
    for (int i = 0; i < nb_vars; i++) {
        if (strcmp(tab_noms[i], nom) == 0) {
            strcpy(tab_valeurs[i], valeur);
            return 0;
        }
    }
    if (nb_vars >= 32) {
        msg_erreur("ocsh: trop de variables\n");
        return -1;
    }
    strcpy(tab_noms[nb_vars], nom);
    strcpy(tab_valeurs[nb_vars], valeur);
    nb_vars++;
    return 0;
}

/* Lit une ligne au clavier (readline si disponible, sinon fgets). A liberer avec free. */
char *lire_ligne(const char *prompt) {
#ifdef USE_READLINE
    char *l = readline(prompt);
    if (l != NULL && l[0] != '\0') {
        add_history(l);
    }
    return l;
#else
    char tampon[1024];
    printf("%s", prompt);
    fflush(stdout);
    if (fgets(tampon, sizeof(tampon), stdin) == NULL) {
        return NULL;
    }
    tampon[strcspn(tampon, "\n")] = '\0';
    return strdup(tampon);
#endif
}

/* $(cmd) : execute cmd dans un fils, recupere sa sortie par un pipe. */
void substituer(char *cmd, char *sortie, int taille) {
    int conduit[2];
    sortie[0] = '\0';
    if (pipe(conduit) == -1) {
        erreur_sys("pipe");
        return;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(conduit[1], STDOUT_FILENO);
        close(conduit[0]);
        close(conduit[1]);
        signal(SIGINT, SIG_DFL);
        int c = executer_ligne(cmd);
        fflush(stdout);
        _exit(c);
    }
    close(conduit[1]);
    if (pid < 0) {
        erreur_sys("fork");
        close(conduit[0]);
        return;
    }
    int total = 0;
    int lu;
    while (total < taille - 1 && (lu = read(conduit[0], sortie + total, taille - 1 - total)) > 0) {
        total += lu;
    }
    close(conduit[0]);
    waitpid(pid, NULL, 0);
    sortie[total] = '\0';
    while (total > 0 && sortie[total - 1] == '\n') {
        total--;
        sortie[total] = '\0';
    }
}

/* Ajoute texte a la fin de la zone de travail (avec controle de taille). */
void ecrire(char *travail, int *pos, const char *texte) {
    for (int k = 0; texte[k] != '\0'; k++) {
        if (*pos < 2046) {
            travail[*pos] = texte[k];
            (*pos)++;
        }
    }
}

#define DEMARRER() \
    if (!dans_mot) { \
        if (tab_mots_cpt >= 63) { \
            erreur = 1; \
            break; \
        } \
        tab_mots[tab_mots_cpt] = &travail[pos]; \
        tab_mots_cpt++; \
        dans_mot = 1; \
    }

/* Decoupe la ligne caractere par caractere : guillemets, \\, $var, ${var}, $?, $!, $(...), `...`.
 * Les mots sont ecrits dans travail ; renvoie le nombre de mots, ou -1 en cas d'erreur. */
int decouper(char *ligne, char *travail, char **tab_mots) {
    int tab_mots_cpt = 0;
    int pos = 0;
    int dans_mot = 0;
    int dans_dq = 0;
    int dans_sq = 0;
    int erreur = 0;
    for (int i = 0; ligne[i] != '\0'; i++) {
        char c = ligne[i];
        if (dans_sq) {
            if (c == '\'') {
                dans_sq = 0;
            }
            else {
                char un[2] = {c, '\0'};
                ecrire(travail, &pos, un);
            }
        }
        else if (c == '\'' && !dans_dq) {
            dans_sq = 1;
            DEMARRER();
        }
        else if (c == '"') {
            dans_dq = !dans_dq;
            DEMARRER();
        }
        else if (c == '\\' && ligne[i + 1] != '\0') {
            DEMARRER();
            i++;
            char un[2] = {ligne[i], '\0'};
            ecrire(travail, &pos, un);
        }
        else if ((c == ' ' || c == '\t') && !dans_dq) {
            if (dans_mot) {
                travail[pos] = '\0';
                pos++;
                dans_mot = 0;
            }
        }
        else if ((c == '$' && ligne[i + 1] == '(') || c == '`') {
            /* $(cmd) ou `cmd` : on repere la fin, puis la sortie de cmd remplace l'expression. */
            char sub[1024];
            int j;
            int longueur;
            if (c == '`') {
                j = i + 1;
                while (ligne[j] != '\0' && ligne[j] != '`') {
                    j++;
                }
                if (ligne[j] != '`') {
                    msg_erreur("ocsh: backtick non ferme\n");
                    erreur = 1;
                    break;
                }
                longueur = j - (i + 1);
                if (longueur > 1023) {
                    longueur = 1023;
                }
                memcpy(sub, &ligne[i + 1], longueur);
                j++;
            }
            else {
                int profondeur = 1;
                j = i + 2;
                while (ligne[j] != '\0' && profondeur > 0) {
                    if (ligne[j] == '(') {
                        profondeur++;
                    }
                    else if (ligne[j] == ')') {
                        profondeur--;
                    }
                    j++;
                }
                if (profondeur != 0) {
                    msg_erreur("ocsh: parenthese non fermee\n");
                    erreur = 1;
                    break;
                }
                longueur = (j - 1) - (i + 2);
                if (longueur > 1023) {
                    longueur = 1023;
                }
                memcpy(sub, &ligne[i + 2], longueur);
            }
            sub[longueur] = '\0';
            char sortie[1024];
            substituer(sub, sortie, sizeof(sortie));
            for (int k = 0; sortie[k] != '\0'; k++) {
                char d = sortie[k];
                if (!dans_dq && (d == ' ' || d == '\t' || d == '\n')) {
                    if (dans_mot) {
                        travail[pos] = '\0';
                        pos++;
                        dans_mot = 0;
                    }
                }
                else {
                    if (!dans_mot) {
                        if (tab_mots_cpt >= 63) {
                            break;
                        }
                        tab_mots[tab_mots_cpt] = &travail[pos];
                        tab_mots_cpt++;
                        dans_mot = 1;
                    }
                    char un[2] = {d, '\0'};
                    ecrire(travail, &pos, un);
                }
            }
            i = j - 1;
        }
        else if (c == '$') {
            char nom[64];
            char special[16];
            char *valeur = NULL;
            int dernier = i;
            int trouve = 0;
            if (ligne[i + 1] == '{') {
                int j = i + 2;
                while (ligne[j] != '\0' && ligne[j] != '}') {
                    j++;
                }
                if (ligne[j] != '}') {
                    msg_erreur("ocsh: accolade non fermee\n");
                    erreur = 1;
                    break;
                }
                int longueur = j - (i + 2);
                if (longueur > 63) {
                    longueur = 63;
                }
                memcpy(nom, &ligne[i + 2], longueur);
                nom[longueur] = '\0';
                valeur = lire_var(nom);
                dernier = j;
                trouve = 1;
            }
            else if (ligne[i + 1] == '?') {
                snprintf(special, sizeof(special), "%d", dernier_code);
                valeur = special;
                dernier = i + 1;
                trouve = 1;
            }
            else if (ligne[i + 1] == '!') {
                if (dernier_pid_bg != 0) {
                    snprintf(special, sizeof(special), "%d", dernier_pid_bg);
                    valeur = special;
                }
                dernier = i + 1;
                trouve = 1;
            }
            else if (isalnum((unsigned char)ligne[i + 1]) || ligne[i + 1] == '_') {
                int j = i + 1;
                while (isalnum((unsigned char)ligne[j]) || ligne[j] == '_') {
                    j++;
                }
                int longueur = j - (i + 1);
                if (longueur > 63) {
                    longueur = 63;
                }
                memcpy(nom, &ligne[i + 1], longueur);
                nom[longueur] = '\0';
                valeur = lire_var(nom);
                dernier = j - 1;
                trouve = 1;
            }
            DEMARRER();
            if (trouve) {
                if (valeur != NULL) {
                    ecrire(travail, &pos, valeur);
                }
                i = dernier;
            }
            else {
                ecrire(travail, &pos, "$");
            }
        }
        else {
            DEMARRER();
            char un[2] = {c, '\0'};
            ecrire(travail, &pos, un);
        }
    }
    if (dans_sq || dans_dq) {
        msg_erreur("ocsh: guillemet non ferme\n");
        erreur = 1;
    }
    if (erreur) {
        return -1;
    }
    if (dans_mot) {
        travail[pos] = '\0';
        pos++;
    }
    tab_mots[tab_mots_cpt] = NULL;
    return tab_mots_cpt;
}

/* Enregistre un job (pid = chef du groupe, dernier = derniere commande) ; etat 1 = en cours, 2 = arrete. */
int ajouter_job(int pid, int dernier, const char *texte, int etat) {
    for (int j = 0; j < MAX_JOBS; j++) {
        if (job_etat[j] == 0) {
            job_pid[j] = pid;
            job_dernier[j] = dernier;
            job_fg[j] = 0;
            job_fini[j] = 0;
            job_etat[j] = etat;
            snprintf(job_texte[j], sizeof(job_texte[j]), "%s", texte);
            return j;
        }
    }
    return -1;
}

int trouver_job_pid(int pid) {
    for (int j = 0; j < MAX_JOBS; j++) {
        if (job_etat[j] != 0 && job_pid[j] == pid) {
            return j;
        }
    }
    return -1;
}

int choisir_job(char **tab_mots, int tab_mots_cpt) {
    if (tab_mots_cpt >= 2) {
        char *arg = tab_mots[1];
        if (arg[0] == '%') {
            arg++;
        }
        int j = atoi(arg) - 1;
        if (j >= 0 && j < MAX_JOBS && job_etat[j] != 0) {
            return j;
        }
        return -1;
    }
    for (int j = MAX_JOBS - 1; j >= 0; j--) {
        if (job_etat[j] != 0) {
            return j;
        }
    }
    return -1;
}

/* Recupere (sans bloquer) les jobs termines : evite les zombies et affiche [n]+ Done. */
void reaper_jobs() {
    int statut;
    int pid;
    for (int j = 0; j < MAX_JOBS; j++) {
        if (job_etat[j] != 0 && job_fini[j]) {
            printf("%s[%d]+ Done%s\t%s\n", COUL(C_VERT), j + 1, COUL(C_RESET), job_texte[j]);
            job_etat[j] = 0;
            job_fini[j] = 0;
        }
    }
    while ((pid = waitpid(-1, &statut, WNOHANG | WUNTRACED)) > 0) {
        int j = trouver_job_pid(pid);
        if (j < 0) {
            continue;
        }
        if (WIFSTOPPED(statut)) {
            job_etat[j] = 2;
            printf("%s[%d]+ Stopped%s\t%s\n", COUL(C_JAUNE), j + 1, COUL(C_RESET), job_texte[j]);
        }
        else {
            printf("%s[%d]+ Done%s\t%s\n", COUL(C_VERT), j + 1, COUL(C_RESET), job_texte[j]);
            job_etat[j] = 0;
            job_fini[j] = 0;
        }
    }
}

/* Attend une commande ou un pipeline au premier plan ; detecte Ctrl+Z (arret) et Ctrl+C.
 * pgid = groupe de processus, dernier = pid de la derniere commande (son code devient $?),
 * pids/n = les processus lances (seulement utiles hors terminal, ou il n'y a pas de groupe). */
int attendre_groupe(int pgid, int dernier, int *pids, int n, const char *texte) {
    int code = 0;
    int arret = 0;
    int statut = 0;
    if (interactif) {
        pid_t r;
        while ((r = waitpid(-pgid, &statut, WUNTRACED)) > 0) {
            if (WIFSTOPPED(statut)) {
                arret = WSTOPSIG(statut);
                break;
            }
            if (r == dernier) {
                code = code_de(statut);
            }
            if (WIFSIGNALED(statut) && WTERMSIG(statut) == SIGINT) {
                interrompu = 1;
            }
        }
        tcsetpgrp(STDIN_FILENO, getpgrp());
    }
    else {
        if (pids == NULL) {
            pids = &dernier;
            n = 1;
        }
        for (int k = 0; k < n; k++) {
            waitpid(pids[k], &statut, 0);
            if (pids[k] == dernier) {
                code = code_de(statut);
            }
            if (WIFSIGNALED(statut) && WTERMSIG(statut) == SIGINT) {
                interrompu = 1;
            }
        }
    }
    int j = trouver_job_pid(pgid);
    if (arret) {
        if (j < 0) {
            j = ajouter_job(pgid, dernier, texte, 2);
        }
        else {
            job_etat[j] = 2;
        }
        if (j >= 0) {
            job_fg[j] = 0;
        }
        printf("\n%s[%d]+ Stopped%s\t%s\n", COUL(C_JAUNE), j + 1, COUL(C_RESET), texte);
        return 128 + arret;
    }
    if (j >= 0) {
        job_etat[j] = 0;
        job_fg[j] = 0;
    }
    return code;
}

/* Commandes propres a ocsh (completion avec Tab) et commandes Unix courantes (suggestions). */
static const char *commandes_ocsh[] = {
    "go", "path", "say", "past", "osinfo", "info", "quit", "export", "jobs", "fg", "bg",
    "list", "show", "copy", "move", "del", "newdir", "newfile", "if", "while", "for", NULL
};
static const char *commandes_unix[] = {
    "ls", "cat", "cp", "mv", "rm", "mkdir", "touch", "grep", "sort", "head", "tail", "wc",
    "echo", "sleep", "find", "diff", "pwd", "clear", "man", "nano", "vim", "gcc", "make", NULL
};

/* Distance entre deux mots : nombre minimal de modifications (ajout, retrait, remplacement,
 * ou echange de deux lettres voisines). */
int distance(const char *a, const char *b) {
    int la = strlen(a);
    int lb = strlen(b);
    if (la > 30 || lb > 30) {
        return 99;
    }
    int d[31][31];
    for (int i = 0; i <= la; i++) {
        d[i][0] = i;
    }
    for (int j = 0; j <= lb; j++) {
        d[0][j] = j;
    }
    for (int i = 1; i <= la; i++) {
        for (int j = 1; j <= lb; j++) {
            int cout = (a[i - 1] == b[j - 1]) ? 0 : 1;
            int m = d[i - 1][j] + 1;
            if (d[i][j - 1] + 1 < m) {
                m = d[i][j - 1] + 1;
            }
            if (d[i - 1][j - 1] + cout < m) {
                m = d[i - 1][j - 1] + cout;
            }
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1] && d[i - 2][j - 2] + 1 < m) {
                m = d[i - 2][j - 2] + 1;
            }
            d[i][j] = m;
        }
    }
    return d[la][lb];
}

/* Commande connue la plus proche de nom (ou NULL si aucune n'est assez proche). */
const char *suggestion(const char *nom) {
    int seuil = (strlen(nom) <= 3) ? 1 : 2;
    const char *meilleure = NULL;
    int meilleure_distance = seuil + 1;
    for (int k = 0; commandes_ocsh[k] != NULL; k++) {
        int dist = distance(nom, commandes_ocsh[k]);
        if (dist < meilleure_distance) {
            meilleure_distance = dist;
            meilleure = commandes_ocsh[k];
        }
    }
    for (int k = 0; commandes_unix[k] != NULL; k++) {
        int dist = distance(nom, commandes_unix[k]);
        if (dist < meilleure_distance) {
            meilleure_distance = dist;
            meilleure = commandes_unix[k];
        }
    }
    return meilleure;
}

/* Message "commande introuvable", avec une suggestion si un nom proche existe. */
void cmd_introuvable(const char *nom) {
    const char *proche = suggestion(nom);
    if (proche != NULL) {
        msg_erreur("ocsh: %s: commande introuvable, vouliez-vous dire : %s ?\n", nom, proche);
    }
    else {
        msg_erreur("ocsh: %s: commande introuvable\n", nom);
    }
}

/* Aide : titre de section et ligne "commande  description" (alignees avec des espaces). */
void titre_aide(const char *titre) {
    printf("\n%s%s%s\n", COUL(C_GRAS), titre, COUL(C_RESET));
}

void ligne_aide(const char *cmd, const char *desc) {
    printf("  %s%s%s", COUL(C_CYAN), cmd, COUL(C_RESET));
    for (int k = strlen(cmd); k < 22; k++) {
        putchar(' ');
    }
    printf("%s\n", desc);
}

int nom_valide(const char *nom) {
    if (!(isalpha((unsigned char)nom[0]) || nom[0] == '_')) {
        return 0;
    }
    for (int k = 1; nom[k] != '\0'; k++) {
        if (!(isalnum((unsigned char)nom[k]) || nom[k] == '_')) {
            return 0;
        }
    }
    return 1;
}

int est_affectation(const char *mot) {
    const char *egal = strchr(mot, '=');
    if (egal == NULL || egal == mot) {
        return 0;
    }
    char nom[64];
    int longueur = egal - mot;
    if (longueur > 63) {
        return 0;
    }
    memcpy(nom, mot, longueur);
    nom[longueur] = '\0';
    return nom_valide(nom);
}

/* Vrai si la commande est interne (executee par le shell lui-meme, sans fork). */
int est_interne(char **tab_mots, int tab_mots_cpt) {
    char *noms[] = {"quit", "path", "go", "say", "osinfo", "info", "past", "export", "jobs", "fg", "bg"};
    for (int k = 0; k < 11; k++) {
        if (strcmp(tab_mots[0], noms[k]) == 0) {
            return 1;
        }
    }
    if (tab_mots_cpt == 1 && est_affectation(tab_mots[0])) {
        return 1;
    }
    return 0;
}

/* Execute une commande interne ; renvoie son code, ou -1 si ce n'en est pas une. */
int executer_interne(char **tab_mots, int tab_mots_cpt) {
    char dossier[1024];
    int code = 0;
    if (strcmp(tab_mots[0], "quit") == 0) {
        quitter_demande = 1;
    }
    else if (strcmp(tab_mots[0], "path") == 0) {
        getcwd(dossier, sizeof(dossier));
        printf("%s%s%s\n", COUL(C_BLEU), dossier, COUL(C_RESET));
    }
    else if (strcmp(tab_mots[0], "go") == 0) {
        if (tab_mots_cpt < 2) {
            msg_erreur("usage: go <dossier>\n");
            code = 1;
        }
        else {
            if (chdir(tab_mots[1]) == -1) {
                erreur_sys("go");
                code = 1;
            }
        }
    }
    else if (strcmp(tab_mots[0], "say") == 0) {
        for (int i = 1; i < tab_mots_cpt; i++) {
            if (i > 1) {
                printf(" ");
            }
            printf("%s", tab_mots[i]);
        }
        printf("\n");
    }
    else if (strcmp(tab_mots[0], "osinfo") == 0) {
        printf("%sSystèmes d'Exploitation%s -- UIR/ESIN\n", COUL(C_CYAN), COUL(C_RESET));
    }
    else if (strcmp(tab_mots[0], "info") == 0) {
        titre_aide("Commandes internes");
        ligne_aide("go <dossier>", "change de dossier");
        ligne_aide("path", "affiche le dossier courant");
        ligne_aide("say <texte>", "affiche le texte");
        ligne_aide("past", "affiche l'historique des commandes");
        ligne_aide("osinfo", "affiche le nom du cours");
        ligne_aide("info", "affiche cette aide");
        ligne_aide("quit", "quitte le shell");
        titre_aide("Alias de commandes Unix");
        ligne_aide("list [dossier]", "liste les fichiers (ls)");
        ligne_aide("show <fichier>", "affiche un fichier (cat)");
        ligne_aide("copy <src> <dst>", "copie un fichier (cp)");
        ligne_aide("move <src> <dst>", "déplace ou renomme (mv)");
        ligne_aide("del <fichier>", "supprime un fichier (rm)");
        ligne_aide("newdir <nom>", "crée un dossier (mkdir)");
        ligne_aide("newfile <nom>", "crée un fichier vide (touch)");
        titre_aide("Redirections, pipe et arrière-plan");
        ligne_aide("cmd > f   cmd >> f", "écrit (ou ajoute) la sortie dans un fichier");
        ligne_aide("cmd < f", "lit l'entrée depuis un fichier");
        ligne_aide("cmd1 -> cmd2", "envoie la sortie de cmd1 à cmd2");
        ligne_aide("cmd &", "lance la commande en arrière-plan");
        titre_aide("Jobs");
        ligne_aide("jobs", "liste les commandes en arrière-plan");
        ligne_aide("fg [n]", "ramène un job au premier plan");
        ligne_aide("bg [n]", "relance un job arrêté en arrière-plan");
        titre_aide("Variables et scripts");
        ligne_aide("nom=valeur", "crée ou modifie une variable");
        ligne_aide("$nom  ${nom}  $?", "valeur d'une variable, code de retour");
        ligne_aide("$(commande)", "remplacé par la sortie de la commande");
        ligne_aide("export <nom>", "rend la variable visible des programmes");
        ligne_aide("if / while / for", "structures de contrôle (scripts)");
        titre_aide("Confort (avec readline)");
        ligne_aide("Tab", "complète les commandes et les fichiers");
        ligne_aide("flèches haut / bas", "parcourent l'historique");
        ligne_aide("Ctrl+R", "cherche dans l'historique");
        printf("\n");
    }
    else if(strcmp(tab_mots[0], "past") == 0){
        for(int i=0;i<nb_hist;i++){
            printf("%s%d%s  %s\n", COUL(C_GRIS), i + 1, COUL(C_RESET), historique[i]);
        }
    }
    else if (strcmp(tab_mots[0], "export") == 0) {
        for (int i = 1; i < tab_mots_cpt; i++) {
            char *egal = strchr(tab_mots[i], '=');
            if (egal != NULL && egal != tab_mots[i]) {
                *egal = '\0';
                if (nom_valide(tab_mots[i]) && definir_var(tab_mots[i], egal + 1) == -1) {
                    code = 1;
                }
            }
            if (!nom_valide(tab_mots[i])) {
                msg_erreur("export: '%s': identifiant invalide\n", tab_mots[i]);
                code = 1;
                continue;
            }
            char *valeur = lire_var(tab_mots[i]);
            if (valeur == NULL) {
                valeur = "";
            }
            setenv(tab_mots[i], valeur, 1);
        }
    }
    else if (tab_mots_cpt == 1 && est_affectation(tab_mots[0])) {
        char *egal = strchr(tab_mots[0], '=');
        *egal = '\0';
        if (definir_var(tab_mots[0], egal + 1) == -1) {
            code = 1;
        }
    }
    else if (strcmp(tab_mots[0], "jobs") == 0) {
        for (int j = 0; j < MAX_JOBS; j++) {
            if (job_etat[j] != 0) {
                printf("%s[%d]%s\t%d\t%s%s%s\t%s\n", COUL(C_GRAS), j + 1, COUL(C_RESET), job_pid[j], job_etat[j] == 1 ? COUL(C_VERT) : COUL(C_JAUNE), job_etat[j] == 1 ? "Running" : "Stopped", COUL(C_RESET), job_texte[j]);
            }
        }
    }
    else if (strcmp(tab_mots[0], "fg") == 0) {
        int j = choisir_job(tab_mots, tab_mots_cpt);
        if (j < 0) {
            msg_erreur("fg: pas de tel job\n");
            code = 1;
        }
        else {
            printf("%s\n", job_texte[j]);
            fflush(stdout);
            job_fg[j] = 1;
            job_etat[j] = 1;
            if (interactif) {
                tcsetpgrp(STDIN_FILENO, job_pid[j]);
            }
            kill(job_pid[j], SIGCONT);
            kill(-job_pid[j], SIGCONT);
            code = attendre_groupe(job_pid[j], job_dernier[j], NULL, 0, job_texte[j]);
        }
    }
    else if (strcmp(tab_mots[0], "bg") == 0) {
        int j = choisir_job(tab_mots, tab_mots_cpt);
        if (j < 0) {
            msg_erreur("bg: pas de tel job\n");
            code = 1;
        }
        else {
            job_fg[j] = 0;
            job_etat[j] = 1;
            kill(job_pid[j], SIGCONT);
            kill(-job_pid[j], SIGCONT);
            printf("[%d] %s &\n", j + 1, job_texte[j]);
        }
    }
    else {
        return -1;
    }
    return code;
}

#define MAX_ETAPES 16

/* Dans un fils : ouvre un fichier et le branche sur le descripteur fd (0 = lecture, sinon ecriture). */
void brancher_fichier(const char *fichier, int ecriture, int ajout, int fd) {
    int flags = O_RDONLY;
    if (ecriture) {
        flags = O_WRONLY | O_CREAT | (ajout ? O_APPEND : O_TRUNC);
    }
    int ouvert = open(fichier, flags, 0644);
    if (ouvert == -1) {
        erreur_sys(fichier);
        _exit(1);
    }
    dup2(ouvert, fd);
    close(ouvert);
}

/* Execute a -> b -> c ... : un fils par commande, relies par des pipes, tous dans le meme groupe de
 * processus (donc Ctrl+C, Ctrl+Z, jobs, fg et bg marchent pour tout le pipeline).
 * Chaque etape peut avoir ses propres redirections (< pour la premiere, > ou >> pour la derniere). */
int executer_pipeline(char **mots, int nb, int arriere_plan, const char *texte) {
    char *alias[]  = {"list", "show", "copy", "move", "del", "newdir", "newfile"};
    char *reelle[] = {"ls",   "cat",  "cp",   "mv",   "rm",  "mkdir",  "touch"};
    char **etape[MAX_ETAPES];
    char *entree[MAX_ETAPES];
    char *sortie[MAX_ETAPES];
    int ajout[MAX_ETAPES];
    int nb_mots[MAX_ETAPES];
    int n_etapes = 1;
    etape[0] = mots;
    for (int i = 0; i < nb; i++) {
        if (strcmp(mots[i], "->") == 0) {
            if (n_etapes >= MAX_ETAPES) {
                msg_erreur("ocsh: trop de commandes dans le pipe (maximum %d)\n", MAX_ETAPES);
                return 2;
            }
            mots[i] = NULL;
            etape[n_etapes] = mots + i + 1;
            n_etapes++;
        }
    }
    /* Pour chaque etape : repere ses redirections, les retire des arguments, remplace l'alias. */
    for (int k = 0; k < n_etapes; k++) {
        char **m = etape[k];
        entree[k] = NULL;
        sortie[k] = NULL;
        ajout[k] = 0;
        int ecrit = 0;
        for (int i = 0; m[i] != NULL; i++) {
            if (strcmp(m[i], "<") == 0 || strcmp(m[i], ">") == 0 || strcmp(m[i], ">>") == 0) {
                if (m[i + 1] == NULL) {
                    msg_erreur("ocsh: erreur de syntaxe : nom de fichier manquant apres une redirection\n");
                    return 2;
                }
                if (m[i][0] == '<') {
                    entree[k] = m[i + 1];
                }
                else {
                    sortie[k] = m[i + 1];
                    ajout[k] = (m[i][1] == '>');
                }
                i++;
            }
            else {
                m[ecrit] = m[i];
                ecrit++;
            }
        }
        m[ecrit] = NULL;
        nb_mots[k] = ecrit;
        if (ecrit == 0) {
            msg_erreur("ocsh: erreur de syntaxe pres de '->'\n");
            return 2;
        }
        for (int i = 0; i < 7; i++) {
            if (strcmp(m[0], alias[i]) == 0) {
                m[0] = reelle[i];
                break;
            }
        }
    }

    pid_t pids[MAX_ETAPES];
    int lances = 0;
    pid_t pgid = 0;
    int lecture = -1;
    fflush(stdout);
    for (int k = 0; k < n_etapes; k++) {
        int tube[2] = {-1, -1};
        if (k < n_etapes - 1 && pipe(tube) == -1) {
            erreur_sys("pipe");
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            if (interactif) {
                setpgid(0, pgid);
                if (k == 0 && !arriere_plan) {
                    tcsetpgrp(STDIN_FILENO, getpid());
                }
            }
            if (lecture != -1) {
                dup2(lecture, STDIN_FILENO);
                close(lecture);
            }
            if (tube[1] != -1) {
                dup2(tube[1], STDOUT_FILENO);
                close(tube[0]);
                close(tube[1]);
            }
            if (entree[k] != NULL) {
                brancher_fichier(entree[k], 0, 0, STDIN_FILENO);
            }
            if (sortie[k] != NULL) {
                brancher_fichier(sortie[k], 1, ajout[k], STDOUT_FILENO);
            }
            if (est_interne(etape[k], nb_mots[k])) {
                int r = executer_interne(etape[k], nb_mots[k]);
                fflush(stdout);
                _exit(r < 0 ? 1 : r);
            }
            signal(SIGINT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);
            signal(SIGTTIN, SIG_DFL);
            signal(SIGTTOU, SIG_DFL);
            execvp(etape[k][0], etape[k]);
            if (errno == ENOENT) {
                cmd_introuvable(etape[k][0]);
            }
            else {
                erreur_sys(etape[k][0]);
            }
            _exit(127);
        }
        if (pid < 0) {
            erreur_sys("fork");
            if (tube[0] != -1) {
                close(tube[0]);
                close(tube[1]);
            }
            break;
        }
        if (pgid == 0) {
            pgid = pid;
        }
        if (interactif) {
            setpgid(pid, pgid);
        }
        pids[lances] = pid;
        lances++;
        if (lecture != -1) {
            close(lecture);
        }
        if (tube[1] != -1) {
            close(tube[1]);
        }
        lecture = tube[0];
    }
    if (lecture != -1) {
        close(lecture);
    }
    if (lances == 0) {
        return 1;
    }
    if (arriere_plan) {
        int j = ajouter_job(pgid, pids[lances - 1], texte, 1);
        if (j >= 0) {
            printf("[%d] %d\n", j + 1, pgid);
        }
        else {
            printf("[%d]\n", pgid);
        }
        dernier_pid_bg = pids[lances - 1];
        return 0;
    }
    if (interactif) {
        tcsetpgrp(STDIN_FILENO, pgid);
    }
    return attendre_groupe(pgid, pids[lances - 1], pids, lances, texte);
}

/* Execute une ligne : alias, redirections, pipe ->, commande interne ou fork + execvp.
 * Renvoie le code de retour (aussi memorise dans $?). */
int executer_ligne(char *ligne) {
    char travail[2048];
    char *tab_mots[64];
    int code = 0;
    int tab_mots_cpt = decouper(ligne, travail, tab_mots);
    if (tab_mots_cpt < 0) {
        dernier_code = 2;
        return 2;
    }
    int vide = (tab_mots_cpt == 0);
    char texte[256];
    snprintf(texte, sizeof(texte), "%s", ligne);
    int lt = strlen(texte);
    while (lt > 0 && (texte[lt - 1] == '&' || texte[lt - 1] == ' ' || texte[lt - 1] == '\t')) {
        lt--;
        texte[lt] = '\0';
    }
    int arriere_plan = 0;
    if (tab_mots_cpt > 0 && strcmp(tab_mots[tab_mots_cpt - 1], "&") == 0) {
        arriere_plan = 1;
        tab_mots[tab_mots_cpt - 1] = NULL;
        tab_mots_cpt--;
    }
    char *alias[]  = {"list", "show", "copy", "move", "del", "newdir", "newfile"};
    char *reelle[] = {"ls",   "cat",  "cp",   "mv",   "rm",  "mkdir",  "touch"};

    if (tab_mots_cpt > 0) {
        for (int i = 0; i < 7; i++) {
            if (strcmp(tab_mots[0], alias[i]) == 0) {
                tab_mots[0] = reelle[i];
                if (i == 0 && tab_mots_cpt < 63) {
                    for (int k = tab_mots_cpt; k >= 1; k--) {
                        tab_mots[k + 1] = tab_mots[k];
                    }
                    tab_mots[1] = "--color=auto";
                    tab_mots_cpt++;
                }
                break;
            }
        }
    }

    int pos_pipe = -1;
    for (int i = 0; i < tab_mots_cpt; i++) {
        if (strcmp(tab_mots[i], "->") == 0) {
            pos_pipe = i;
            break;
        }
    }

    char *fichier_sortie = NULL;
    char *fichier_entree = NULL;
    int ajout = 0;
    int coupe = -1;

    int erreur_redir = 0;
    for (int i = 0; i < tab_mots_cpt; i++) {
        if ((strcmp(tab_mots[i], ">") == 0 || strcmp(tab_mots[i], ">>") == 0 || strcmp(tab_mots[i], "<") == 0)
            && i + 1 >= tab_mots_cpt) {
            erreur_redir = 1;
        }
        if (strcmp(tab_mots[i], ">") == 0) {
            if (i + 1 < tab_mots_cpt) {
                fichier_sortie = tab_mots[i + 1];
            }
            ajout = 0;
            if (coupe == -1) {
                coupe = i;
            }
        }
        else if (strcmp(tab_mots[i], ">>") == 0) {
            if (i + 1 < tab_mots_cpt) {
                fichier_sortie = tab_mots[i + 1];
            }
            ajout = 1;
            if (coupe == -1) {
                coupe = i;
            }
        }
        else if (strcmp(tab_mots[i], "<") == 0) {
            if (i + 1 < tab_mots_cpt) {
                fichier_entree = tab_mots[i + 1];
            }
            if (coupe == -1) {
                coupe = i;
            }
        }
    }

    if (erreur_redir) {
        msg_erreur("ocsh: erreur de syntaxe : nom de fichier manquant apres une redirection\n");
        dernier_code = 2;
        return 2;
    }

    if (coupe != -1 && pos_pipe == -1) {
        tab_mots[coupe] = NULL;
        tab_mots_cpt = coupe;
    }

    if (tab_mots_cpt > 0) {
        if (pos_pipe != -1) {
            code = executer_pipeline(tab_mots, tab_mots_cpt, arriere_plan, texte);
        }
        else if (est_interne(tab_mots, tab_mots_cpt)) {
            int sauve = -1;
            int ok = 1;
            if (fichier_sortie != NULL) {
                fflush(stdout);
                int flags = O_WRONLY | O_CREAT;
                if (ajout == 1) {
                    flags = flags | O_APPEND;
                }
                else {
                    flags = flags | O_TRUNC;
                }
                int fd = open(fichier_sortie, flags, 0644);
                if (fd == -1) {
                    erreur_sys(fichier_sortie);
                    code = 1;
                    ok = 0;
                }
                else {
                    sauve = dup(STDOUT_FILENO);
                    dup2(fd, STDOUT_FILENO);
                    close(fd);
                }
            }
            if (ok) {
                code = executer_interne(tab_mots, tab_mots_cpt);
            }
            if (sauve != -1) {
                fflush(stdout);
                dup2(sauve, STDOUT_FILENO);
                close(sauve);
            }
        }
        else {
            fflush(stdout);
            pid_t pid_f = fork();
            if (pid_f == 0) {
                if (interactif) {
                    setpgid(0, 0);
                    if (arriere_plan == 0) {
                        tcsetpgrp(STDIN_FILENO, getpid());
                    }
                }
                if (fichier_entree != NULL) {
                    int fd_in = open(fichier_entree, O_RDONLY);
                    if (fd_in == -1) {
                        erreur_sys(fichier_entree);
                        _exit(1);
                    }
                    dup2(fd_in, STDIN_FILENO);
                    close(fd_in);
                }
                if (fichier_sortie != NULL) {
                    int flags = O_WRONLY | O_CREAT;
                    if (ajout == 1) {
                        flags = flags | O_APPEND;
                    }
                    else {
                        flags = flags | O_TRUNC;
                    }
                    int fd = open(fichier_sortie, flags, 0644);
                    if (fd == -1) {
                        erreur_sys(fichier_sortie);
                        _exit(1);
                    }
                    dup2(fd, STDOUT_FILENO);
                    close(fd);
                }
                signal(SIGINT,SIG_DFL);
                signal(SIGTSTP, SIG_DFL);
                signal(SIGTTIN, SIG_DFL);
                signal(SIGTTOU, SIG_DFL);
                execvp(tab_mots[0], tab_mots);
                if (errno == ENOENT) {
                    cmd_introuvable(tab_mots[0]);
                }
                else {
                    erreur_sys(tab_mots[0]);
                }
                _exit(127);
            }
            else if (pid_f > 0) {
                if (interactif) {
                    setpgid(pid_f, pid_f);
                }
                if (arriere_plan == 1) {
                    int j = ajouter_job(pid_f, pid_f, texte, 1);
                    if (j >= 0) {
                        printf("[%d] %d\n", j + 1, pid_f);
                    }
                    else {
                        printf("[%d]\n", pid_f);
                    }
                    dernier_pid_bg = pid_f;
                }
                else {
                    if (interactif) {
                        tcsetpgrp(STDIN_FILENO, pid_f);
                    }
                    code = attendre_groupe(pid_f, pid_f, &pid_f, 1, texte);
                }
            }
            else {
                erreur_sys("fork");
                code = 1;
            }
        }
    }
    if (!vide) {
        dernier_code = code;
    }
    return code;
}

int mot_cle(const char *s, const char *kw) {
    int l = strlen(kw);
    return strncmp(s, kw, l) == 0 && (s[l] == '\0' || s[l] == ' ' || s[l] == '\t');
}

int est_ouvrant(const char *s) {
    return mot_cle(s, "if") || mot_cle(s, "while") || mot_cle(s, "for");
}

int est_fermant(const char *s) {
    return mot_cle(s, "fi") || mot_cle(s, "done");
}

int trouver_fermeture(char **st, int i, int fin) {
    int niveau = 0;
    for (int k = i; k < fin; k++) {
        if (est_ouvrant(st[k])) {
            niveau++;
        }
        else if (est_fermant(st[k])) {
            niveau--;
            if (niveau == 0) {
                return k;
            }
        }
    }
    return -1;
}

int trouver_niveau(char **st, int debut, int fin, const char *kw) {
    int niveau = 0;
    for (int k = debut; k < fin; k++) {
        if (est_ouvrant(st[k])) {
            niveau++;
        }
        else if (est_fermant(st[k])) {
            niveau--;
        }
        else if (niveau == 0 && mot_cle(st[k], kw)) {
            return k;
        }
    }
    return -1;
}

int executer_condition(char **st, int i, int longueur_mot, int mot_fin) {
    char *reste = st[i] + longueur_mot;
    while (*reste == ' ' || *reste == '\t') {
        reste++;
    }
    int code = 0;
    if (*reste != '\0') {
        code = executer_ligne(reste);
    }
    if (mot_fin > i + 1) {
        code = executer_bloc(st, i + 1, mot_fin);
    }
    return code;
}

/* Execute les instructions st[debut..fin-1] ; gere if, while et for (recursif pour l'imbrication). */
int executer_bloc(char **st, int debut, int fin) {
    int code = 0;
    int i = debut;
    while (i < fin && !quitter_demande && !interrompu) {
        if (mot_cle(st[i], "if")) {
            int fi = trouver_fermeture(st, i, fin);
            if (fi < 0) {
                msg_erreur("ocsh: 'fi' manquant\n");
                return 2;
            }
            int alors = trouver_niveau(st, i + 1, fi, "then");
            if (alors < 0) {
                msg_erreur("ocsh: 'then' manquant\n");
                return 2;
            }
            int sinon = trouver_niveau(st, alors + 1, fi, "else");
            int c = executer_condition(st, i, 2, alors);
            int fin_alors = (sinon >= 0) ? sinon : fi;
            if (c == 0) {
                code = executer_bloc(st, alors + 1, fin_alors);
            }
            else if (sinon >= 0) {
                code = executer_bloc(st, sinon + 1, fi);
            }
            else {
                code = 0;
            }
            i = fi + 1;
        }
        else if (mot_cle(st[i], "while")) {
            int fini = trouver_fermeture(st, i, fin);
            if (fini < 0) {
                msg_erreur("ocsh: 'done' manquant\n");
                return 2;
            }
            int faire = trouver_niveau(st, i + 1, fini, "do");
            if (faire < 0) {
                msg_erreur("ocsh: 'do' manquant\n");
                return 2;
            }
            while (!quitter_demande && !interrompu) {
                int c = executer_condition(st, i, 5, faire);
                if (c != 0) {
                    break;
                }
                code = executer_bloc(st, faire + 1, fini);
            }
            i = fini + 1;
        }
        else if (mot_cle(st[i], "for")) {
            int fini = trouver_fermeture(st, i, fin);
            if (fini < 0) {
                msg_erreur("ocsh: 'done' manquant\n");
                return 2;
            }
            int faire = trouver_niveau(st, i + 1, fini, "do");
            char travail_for[2048];
            char *mots[64];
            int nb = decouper(st[i], travail_for, mots);
            if (faire < 0 || nb < 3 || strcmp(mots[2], "in") != 0) {
                msg_erreur("ocsh: erreur de syntaxe dans 'for'\n");
                return 2;
            }
            for (int k = 3; k < nb && !quitter_demande && !interrompu; k++) {
                definir_var(mots[1], mots[k]);
                code = executer_bloc(st, faire + 1, fini);
            }
            i = fini + 1;
        }
        else if (est_fermant(st[i]) || mot_cle(st[i], "then") || mot_cle(st[i], "else") || mot_cle(st[i], "do")) {
            msg_erreur("ocsh: erreur de syntaxe pres de '%s'\n", st[i]);
            return 2;
        }
        else {
            code = executer_ligne(st[i]);
            i++;
        }
    }
    return code;
}

char *stmts[2048];
int nb_stmts = 0;

void ajouter_stmt(char *texte) {
    while (*texte == ' ' || *texte == '\t') {
        texte++;
    }
    int l = strlen(texte);
    while (l > 0 && (texte[l - 1] == ' ' || texte[l - 1] == '\t' || texte[l - 1] == '\r')) {
        l--;
        texte[l] = '\0';
    }
    if (l == 0 || texte[0] == '#') {
        return;
    }
    char *mots[] = {"then", "do", "else"};
    for (int k = 0; k < 3; k++) {
        if (mot_cle(texte, mots[k])) {
            if (nb_stmts < 2048) {
                stmts[nb_stmts] = strdup(mots[k]);
                nb_stmts++;
            }
            ajouter_stmt(texte + strlen(mots[k]));
            return;
        }
    }
    if (nb_stmts < 2048) {
        stmts[nb_stmts] = strdup(texte);
        nb_stmts++;
    }
}

/* Coupe une ligne de script sur les ; (hors guillemets et parentheses) en instructions. */
void decouper_ligne_script(char *ligne) {
    int debut = 0;
    int dq = 0;
    int sq = 0;
    int par = 0;
    for (int i = 0; ; i++) {
        char c = ligne[i];
        if (c == '\\' && ligne[i + 1] != '\0') {
            i++;
            continue;
        }
        if (c == '\0' || (c == ';' && !dq && !sq && par == 0)) {
            ligne[i] = '\0';
            ajouter_stmt(ligne + debut);
            if (c == '\0') {
                break;
            }
            debut = i + 1;
            continue;
        }
        if (c == '"' && !sq) {
            dq = !dq;
        }
        else if (c == '\'' && !dq) {
            sq = !sq;
        }
        else if (!dq && !sq) {
            if (c == '(') {
                par++;
            }
            else if (c == ')' && par > 0) {
                par--;
            }
        }
    }
}

void liberer_stmts() {
    for (int i = 0; i < nb_stmts; i++) {
        free(stmts[i]);
    }
    nb_stmts = 0;
}

int profondeur_stmts() {
    int profondeur = 0;
    for (int i = 0; i < nb_stmts; i++) {
        if (est_ouvrant(stmts[i])) {
            profondeur++;
        }
        else if (est_fermant(stmts[i])) {
            profondeur--;
        }
    }
    return profondeur;
}

/* Mode script : lit tout le fichier, puis execute les instructions. */
int lancer_script(const char *chemin) {
    FILE *f = fopen(chemin, "r");
    if (f == NULL) {
        erreur_sys(chemin);
        return 127;
    }
    char tampon[1024];
    while (fgets(tampon, sizeof(tampon), f) != NULL) {
        tampon[strcspn(tampon, "\n")] = '\0';
        decouper_ligne_script(tampon);
    }
    fclose(f);
    int code = executer_bloc(stmts, 0, nb_stmts);
    liberer_stmts();
    return code;
}

#ifdef USE_READLINE
/* Generateur de completion : renvoie, a chaque appel, une commande ocsh qui commence par texte. */
char *generateur_commandes(const char *texte, int etat) {
    static int k;
    static int longueur;
    if (etat == 0) {
        k = 0;
        longueur = strlen(texte);
    }
    while (commandes_ocsh[k] != NULL) {
        const char *nom = commandes_ocsh[k];
        k++;
        if (strncmp(nom, texte, longueur) == 0) {
            return strdup(nom);
        }
    }
    return NULL;
}

/* Appele quand on appuie sur Tab : on complete un nom de commande en debut de ligne, apres -> ou apres ; ;
 * sinon (ou s'il n'y a aucune commande correspondante) readline complete les noms de fichiers. */
char **completer_ocsh(const char *texte, int debut, int fin) {
    (void)fin;
    int k = debut - 1;
    while (k >= 0 && rl_line_buffer[k] == ' ') {
        k--;
    }
    int commande = 0;
    if (k < 0) {
        commande = 1;
    }
    else if (rl_line_buffer[k] == ';' || rl_line_buffer[k] == '(') {
        commande = 1;
    }
    else if (k >= 1 && rl_line_buffer[k] == '>' && rl_line_buffer[k - 1] == '-') {
        commande = 1;
    }
    if (commande) {
        return rl_completion_matches(texte, generateur_commandes);
    }
    return NULL;
}
#endif

/* Message d'accueil : logo en caracteres ASCII (en couleur seulement dans un terminal). */
void afficher_banniere() {
    printf("\n");
    printf("  %s%s%s\n", COUL(C_CYAN), "  ___     ____   ____    _   _ ", COUL(C_RESET));
    printf("  %s%s%s\n", COUL(C_CYAN), " / _ \\   / ___| / ___|  | | | |", COUL(C_RESET));
    printf("  %s%s%s\n", COUL(C_CYAN), "| | | | | |     \\___ \\  | |_| |", COUL(C_RESET));
    printf("  %s%s%s\n", COUL(C_BLEU), "| |_| | | |___   ___) | |  _  |", COUL(C_RESET));
    printf("  %s%s%s\n", COUL(C_BLEU), " \\___/   \\____| |____/  |_| |_|", COUL(C_RESET));
    printf("\n  %smini-shell écrit en C%s  |  Systèmes d'Exploitation — UIR / ESIN\n", COUL(C_GRAS), COUL(C_RESET));
    printf("  ----------------------------------------------------------\n\n");
    printf("  Il lit les commandes tapées au clavier, les exécute,\n");
    printf("  puis réaffiche son invite \"ocsh>\".\n");
    printf("  Tape %sinfo%s pour voir les commandes disponibles.\n", COUL(C_CYAN), COUL(C_RESET));
#ifndef USE_READLINE
    printf("  %s(compilé sans readline : pas de Tab ni de flèches)%s\n", COUL(C_JAUNE), COUL(C_RESET));
#endif
    printf("\n");
}

int main(int nb_args, char *args[]){
    struct sigaction action_chld;
    action_chld.sa_handler = sur_sigchld;
    sigemptyset(&action_chld.sa_mask);
    action_chld.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &action_chld, NULL);
    if (nb_args >= 2) {
        return lancer_script(args[1]);
    }
    afficher_banniere();
    char racine[1024];
    getcwd(racine, sizeof(racine));
    char dossier[1024];
    getcwd(dossier, sizeof(dossier));
    int n = strlen(racine);
    interactif = isatty(STDIN_FILENO);
#ifdef USE_READLINE
    rl_attempted_completion_function = completer_ocsh;
#endif
    signal(SIGINT,SIG_IGN);
    if (interactif) {
        signal(SIGTSTP, SIG_IGN);
        signal(SIGTTIN, SIG_IGN);
        signal(SIGTTOU, SIG_IGN);
    }

    FILE *rc = fopen(".ocshrc", "r");
    if (rc == NULL) {
        char *maison = getenv("HOME");
        if (maison != NULL) {
            char chemin[1200];
            snprintf(chemin, sizeof(chemin), "%s/.ocshrc", maison);
            rc = fopen(chemin, "r");
        }
    }
    if (rc != NULL) {
        char ligne_rc[1024];
        while (fgets(ligne_rc, sizeof(ligne_rc), rc) != NULL) {
            ligne_rc[strcspn(ligne_rc, "\n")] = '\0';
            executer_ligne(ligne_rc);
            if (quitter_demande) {
                break;
            }
        }
        quitter_demande = 0;
        fclose(rc);
    }

    while (1) {
        reaper_jobs();
        char prompt[2048];
        getcwd(dossier, sizeof(dossier));
        const char *cc = interactif ? PC(C_CYAN) : "";
        const char *cb = interactif ? PC(C_BLEU) : "";
        const char *cg = interactif ? (dernier_code == 0 ? PC(C_VERT) : PC(C_ROUGE)) : "";
        const char *cr = interactif ? PC(C_RESET) : "";
        char marque[160] = "";
        if (interactif && a_marqueur && dernier_code != 0 && dernier_code != 128 + SIGTSTP) {
            snprintf(marque, sizeof(marque), "%s[Code erreur : %d]%s ", PC(C_ROUGE), dernier_code, PC(C_RESET));
        }
        if (interactif && a_marqueur && duree_derniere >= 1.0) {
            char duree[64];
            snprintf(duree, sizeof(duree), "%s(%.1fs)%s ", PC(C_GRIS), duree_derniere, PC(C_RESET));
            strncat(marque, duree, sizeof(marque) - strlen(marque) - 1);
        }
        if (strcmp(dossier, racine) == 0) {
            snprintf(prompt, sizeof(prompt), "%s%socsh%s%s>%s ", marque, cc, cr, cg, cr);
        }
        else if (strncmp(dossier, racine, n) == 0 && dossier[n] == '/') {
            snprintf(prompt, sizeof(prompt), "%s%socsh%s%s%s%s%s>%s ", marque, cc, cr, cb, dossier + n, cr, cg, cr);
        }
        else {
            snprintf(prompt, sizeof(prompt), "%s%socsh%s:%s%s%s%s>%s ", marque, cc, cr, cb, dossier, cr, cg, cr);
        }

        char *ligne = lire_ligne(prompt);
        if (ligne == NULL) {
            printf("\n");
            break;
        }
        if (strlen(ligne) >= 1024) {
            msg_erreur("ocsh: ligne trop longue\n");
            free(ligne);
            continue;
        }
        if (ligne[0] != '\0' && nb_hist < 100) {
            strcpy(historique[nb_hist], ligne);
            nb_hist++;
        }
        char *debut = ligne;
        while (*debut == ' ' || *debut == '\t') {
            debut++;
        }
        struct timespec t0;
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (est_ouvrant(debut)) {
            liberer_stmts();
            decouper_ligne_script(ligne);
            while (profondeur_stmts() > 0) {
                char *suite = lire_ligne("> ");
                if (suite == NULL) {
                    break;
                }
                decouper_ligne_script(suite);
                free(suite);
            }
            if (profondeur_stmts() > 0) {
                msg_erreur("ocsh: bloc non termine\n");
            }
            else {
                interrompu = 0;
                signal(SIGINT, sur_sigint);
                executer_bloc(stmts, 0, nb_stmts);
                signal(SIGINT, SIG_IGN);
            }
            liberer_stmts();
        }
        else {
            executer_ligne(ligne);
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (*debut != '\0') {
            duree_derniere = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
            a_marqueur = 1;
        }
        free(ligne);
        if (quitter_demande) {
            break;
        }
    }
    return 0;
}