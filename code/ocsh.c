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

/* ==================================================================
 * PARTIE 1 : VARIABLES GLOBALES
 * couleurs, historique, variables du shell, table des jobs
 * ================================================================== */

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
char historique[100][1024];  /* 100 commandes tapees, 1024 caracteres au maximum chacune (commande past) */
int nb_hist = 0;  /* nombre de commandes deja stockees (= indice de la prochaine place libre) */
char tab_noms[32][64];  /* noms des variables du shell : 32 au maximum, 63 caracteres chacun */
char tab_valeurs[32][256];  /* valeurs des variables : la valeur de tab_noms[i] est tab_valeurs[i] */
int nb_vars = 0;  /* nombre de variables du shell deja definies */
int dernier_code = 0;  /* code de retour de la derniere commande ($?) */
int dernier_pid_bg = 0;  /* pid de la derniere commande lancee en arriere-plan ($!) */
int quitter_demande = 0;  /* mis a 1 par quit : la boucle principale s'arrete */
int interactif = 0;  /* 1 si l'entree est un terminal (active groupes de processus et tcsetpgrp) */
double duree_derniere = 0;  /* duree de la derniere commande en secondes (affichee dans le prompt) */
int a_marqueur = 0;  /* 1 des qu'une commande a ete executee : le prompt peut afficher code d'erreur et duree */
volatile sig_atomic_t interrompu = 0;  /* mis a 1 par Ctrl+C ; volatile car un gestionnaire de signal le modifie */
#define MAX_JOBS 32
int job_pid[MAX_JOBS];  /* pid du chef de groupe de chaque job */
int job_etat[MAX_JOBS];  /* etat du job : 0 libre, 1 en cours, 2 arrete */
char job_texte[MAX_JOBS][256];  /* texte de la commande, affiche par jobs */
int job_dernier[MAX_JOBS];                 /* pid de la derniere commande du job (son code devient $?) */
volatile sig_atomic_t job_fg[MAX_JOBS];    /* 1 si le job est attendu au premier plan (le handler n'y touche pas) */
volatile sig_atomic_t job_fini[MAX_JOBS];  /* 1 si tous les processus du job sont termines et recoltes */

/* ==================================================================
 * PARTIE 2 : FONCTIONS UTILITAIRES
 * signaux, messages d'erreur, variables, lecture de ligne, $(...)
 * ================================================================== */

/* Gestionnaire de Ctrl+C (SIGINT), actif seulement pendant l'execution d'un script.
 * Il ne fait que lever le drapeau interrompu : les boucles de executer_bloc le verifient
 * a chaque tour et s'arretent proprement. Un gestionnaire doit rester le plus court possible. */
void sur_sigint(int numero) {
    (void)numero;
    interrompu = 1;
}

/* SIGCHLD : recolte tout de suite, sans bloquer, les processus des jobs d'arriere-plan termines.
 * Ainsi aucun zombie ne reste, meme si on ne tape rien. L'affichage "Done" se fait au prompt suivant. */
void sur_sigchld(int numero) {
    /* Le numero du signal ne sert pas ici : le (void) evite seulement l'avertissement "parametre
     * inutilise". */
    (void)numero;
    /* On sauvegarde errno : ce gestionnaire peut interrompre le programme n'importe quand, et
     * waitpid modifie errno. */
    int sauve = errno;
    /* BLOC 1 : on examine chaque job de la table. */
    for (int j = 0; j < MAX_JOBS; j++) { // Parcourir toute la table des JOBS
        /* On saute (continue = passer au job suivant) les jobs qui ne nous concernent pas : libre
         * ou arrete (etat different de 1), attendu au premier plan, ou deja marque termine. */
        if (job_etat[j] != 1 || job_fg[j] || job_fini[j]) {
            continue; // Si la condition est vraie j++
        }
        int statut;
        pid_t r;
        /* -pgid : n'importe quel processus du groupe (tout le pipeline) ; hors terminal, le chef seul. */
        int cible = interactif ? -job_pid[j] : job_pid[j];
        /* BLOC 2 : on recolte, sans bloquer (WNOHANG), tous les fils termines de ce job. waitpid
         * renvoie un pid (> 0) tant qu'il en trouve un. Le corps est vide car tout le travail est
         * dans la condition. */
        while ((r = waitpid(cible, &statut, WNOHANG)) > 0) {
        }
        /* BLOC 3 : ECHILD signifie "plus aucun fils dans ce job", donc le job est entierement
         * termine. On le note seulement ; l'affichage "Done" est fait plus tard par reaper_jobs. */
        if (r == -1 && errno == ECHILD) { // Si r est égale à -1 et errno égale ECHILD ==> Job fini
            job_fini[j] = 1;
        }
    }
    /* On remet errno comme avant l'interruption. */
    errno = sauve;
}

// Déclaration des 2 fonctions

int executer_ligne(char *ligne);
int executer_bloc(char **st, int debut, int fin);

/* Affiche un message d'erreur sur stderr (en rouge si c'est un terminal). */
void msg_erreur(const char *format, ...) {
    /* Les "..." de la signature sont des arguments en nombre variable, comme pour printf : va_list
     * sert a les parcourir. */
    va_list args;
    /* Debut de la lecture des arguments variables, juste apres le parametre format. */
    va_start(args, format);
    /* On n'utilise la couleur que si les erreurs vont vers un terminal (pas vers un fichier). */
    int couleur = isatty(STDERR_FILENO);
    if (couleur) {
        /* Active le rouge. */
        fputs(C_ROUGE, stderr);
    }
    /* Affiche le message comme printf, mais sur stderr (la sortie des erreurs) et avec une va_list. */
    vfprintf(stderr, format, args);
    if (couleur) {
        /* Remet la couleur normale. */
        fputs(C_RESET, stderr);
    }
    /* Fin de la lecture des arguments variables (obligatoire). */
    va_end(args);
}

/* Comme perror, mais en rouge : "contexte: message du systeme". */
void erreur_sys(const char *contexte) {
    /* errno contient le numero de la derniere erreur systeme ; strerror le transforme en texte
     * lisible (ex. No such file or directory). */
    msg_erreur("%s: %s\n", contexte, strerror(errno));
}

/* Transforme le statut de waitpid en code de retour (128 + n si tue par le signal n). */
int code_de(int statut) {
    /* Cas 1 : le processus s'est termine normalement : on renvoie son code de sortie (0 = succes). */
    if (WIFEXITED(statut)) {
        return WEXITSTATUS(statut);
    }
    /* Cas 2 : il a ete tue par un signal n (ex. Ctrl+C = signal 2) : convention des shells, le code
     * vaut 128 + n. */
    if (WIFSIGNALED(statut)) {
        return 128 + WTERMSIG(statut);
    }
    /* Autre cas (par exemple processus seulement arrete) : code d'erreur generique. */
    return 1;
}

/* Valeur d'une variable du shell, sinon de l'environnement, sinon NULL. */
char *lire_var(const char *nom) {
    /* 1) On cherche d'abord parmi les variables creees dans ocsh (tab_noms et tab_valeurs vont par
     * paires). */
    for (int i = 0; i < nb_vars; i++) {
        /* strcmp renvoie 0 quand les deux chaines sont identiques (on ne peut pas comparer des
         * chaines avec ==). */
        if (strcmp(tab_noms[i], nom) == 0) {
            return tab_valeurs[i];
        }
    }
    /* 2) Sinon on regarde dans l'environnement du systeme (HOME, PATH...) ; getenv renvoie NULL si
     * la variable n'existe pas. */
    return getenv(nom);
}

/* Cree ou modifie une variable (0 = succes, -1 = erreur). */
int definir_var(const char *nom, const char *valeur) {
    /* BLOC 1 : verification des tailles (le tableau accepte 63 caracteres pour un nom et 255 pour
     * une valeur, plus la fin de chaine) pour ne jamais deborder. */
    if (strlen(nom) >= 64 || strlen(valeur) >= 256) {
        msg_erreur("ocsh: nom ou valeur trop long\n");
        return -1;
    }
    /* BLOC 2 : si la variable existe deja, on remplace seulement sa valeur. */
    for (int i = 0; i < nb_vars; i++) {
        if (strcmp(tab_noms[i], nom) == 0) {
            strcpy(tab_valeurs[i], valeur);
            return 0;
        }
    }
    /* BLOC 3 : sinon c'est une nouvelle variable ; refus si le tableau est plein (32 variables au
     * maximum). */
    if (nb_vars >= 32) {
        msg_erreur("ocsh: trop de variables\n");
        return -1;
    }
    /* On ajoute la variable dans la premiere case libre (nom et valeur), puis on augmente le
     * compteur. */
    strcpy(tab_noms[nb_vars], nom);
    strcpy(tab_valeurs[nb_vars], valeur);
    nb_vars++;
    return 0;
}

/* Lit une ligne au clavier (readline si disponible, sinon fgets). A liberer avec free. */
char *lire_ligne(const char *prompt) {
    /* Deux versions selon la compilation : avec readline (fleches, historique, Tab) ou sans
     * (fgets). */
#ifdef USE_READLINE
    /* readline affiche le prompt et lit la ligne ; elle renvoie NULL sur Ctrl+D. */
    char *l = readline(prompt);
    if (l != NULL && l[0] != '\0') {
        /* On ne memorise dans l'historique de readline que les lignes non vides. */
        add_history(l);
    }
    return l;
#else
    /* Version simple : on lit avec fgets dans un tableau de 1024 caracteres. */
    char tampon[1024];
    printf("%s", prompt);
    /* Force l'affichage immediat du prompt (sinon il peut rester en attente dans le tampon). */
    fflush(stdout);
    /* fgets renvoie NULL a la fin de l'entree (Ctrl+D). */
    if (fgets(tampon, sizeof(tampon), stdin) == NULL) {
        return NULL;
    }
    /* strcspn donne la position du retour a la ligne ; on y met la fin de chaine pour l'enlever. */
    tampon[strcspn(tampon, "\n")] = '\0';
    /* strdup fait une copie en memoire dynamique (le tableau local disparait a la fin de la
     * fonction) ; l'appelant devra faire free. */
    return strdup(tampon);
#endif
}

/* $(cmd) : execute cmd dans un fils, recupere sa sortie par un pipe. */
void substituer(char *cmd, char *sortie, int taille) {
    /* BLOC 1 : creation d'un tube (pipe). conduit[0] = bout de lecture, conduit[1] = bout
     * d'ecriture. */
    int conduit[2];
    sortie[0] = '\0';
    if (pipe(conduit) == -1) {
        erreur_sys("pipe");
        return;
    }
    /* On vide l'affichage en attente avant le fork, sinon le fils en heriterait une copie et
     * l'afficherait en double. */
    fflush(stdout);
    /* BLOC 2 : on cree un fils. pid vaut 0 dans le fils, un nombre positif dans le pere, et -1 si
     * fork a echoue. */
    pid_t pid = fork();
    /* --- Code du FILS : il execute la commande dont la sortie ira dans le tube. --- */
    if (pid == 0) {
        /* Dans le fils : la sortie standard (1) devient le bout d'ecriture du pipe,
         * donc tout ce que la commande affiche part dans le pipe au lieu de l'ecran. */
        dup2(conduit[1], STDOUT_FILENO);
        close(conduit[0]);
        close(conduit[1]);
        /* Le shell ignore SIGINT et le fils en herite : on remet le comportement normal pour que
         * Ctrl+C puisse l'arreter. */
        signal(SIGINT, SIG_DFL);
        /* On execute la commande ; tout ce qu'elle affiche part dans le tube. */
        int c = executer_ligne(cmd);
        fflush(stdout);
        /* Le fils se termine avec le code de la commande (_exit : pas de nettoyage herite du pere). */
        _exit(c);
    }
    /* Le pere ferme son bout d'ecriture : sinon read ne verrait jamais la fin des donnees. */
    close(conduit[1]);
    if (pid < 0) {
        erreur_sys("fork");
        close(conduit[0]);
        return;
    }
    /* BLOC 3 : le PERE lit dans le tube ce que le fils ecrit, morceau par morceau, jusqu'a la fin
     * des donnees (read renvoie 0). On garde une case libre pour la fin de chaine. */
    int total = 0;
    int lu;
    while (total < taille - 1 && (lu = read(conduit[0], sortie + total, taille - 1 - total)) > 0) {
        total += lu;
    }
    close(conduit[0]);
    /* On attend la fin du fils pour qu'il ne reste pas zombie. */
    waitpid(pid, NULL, 0);
    /* read ne termine pas la chaine : on le fait a la main. */
    sortie[total] = '\0';
    /* Comme dans un vrai shell, $(...) supprime les retours a la ligne places a la fin. */
    while (total > 0 && sortie[total - 1] == '\n') {
        total--;
        sortie[total] = '\0';
    }
}

/* ==================================================================
 * PARTIE 3 : decouper()
 * transforme une ligne en mots (guillemets, $var, $(...))
 * ================================================================== */

/* Ajoute texte a la fin de la zone de travail (avec controle de taille). */
void ecrire(char *travail, int *pos, const char *texte) {
    /* On recopie texte lettre par lettre, a la suite de ce qui est deja ecrit dans travail. */
    for (int k = 0; texte[k] != '\0'; k++) {
        /* Protection : on n'ecrit que s'il reste de la place (travail fait 2048 cases) ; sinon le
         * surplus est ignore. */
        if (*pos < 2046) {
            /* pos est un pointeur : *pos est la position courante. On le passe par adresse pour que
             * decouper voie la mise a jour. */
            travail[*pos] = texte[k];
            /* Les parentheses sont necessaires : on avance la position (la valeur), pas le
             * pointeur. */
            (*pos)++;
        }
    }
}

/* Macro DEMARRER : "si on n'est pas deja dans un mot, en commencer un nouveau". Elle note l'adresse
 * du debut du mot dans tab_mots (c'est la liste d'arguments qu'on donnera a execvp), compte le mot
 * et refuse plus de 63 mots. C'est une macro et non une fonction car elle utilise les variables de
 * decouper et doit pouvoir faire un break. */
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
    /* Etat de depart. tab_mots_cpt = nombre de mots trouves ; pos = position d'ecriture dans
     * travail ; dans_mot / dans_dq / dans_sq = drapeaux (dans un mot ? dans des "..." ? dans des
     * '...' ?) ; erreur = 1 si la ligne est invalide. */
    int tab_mots_cpt = 0;
    int pos = 0;
    int dans_mot = 0;
    int dans_dq = 0;
    int dans_sq = 0;
    int erreur = 0;
    /* On lit la ligne lettre par lettre. Pour chaque lettre c, c'est le PREMIER cas vrai de la
     * chaine if / else if ci-dessous qui s'applique. */
    for (int i = 0; ligne[i] != '\0'; i++) {
        char c = ligne[i];
        /* CAS 1 : on est dans des guillemets simples '...' : tout est litteral. Le ' de fermeture
         * n'est pas ecrit, toutes les autres lettres le sont telles quelles (meme $). */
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
            /* CAS 2 : un ' en dehors des guillemets doubles ouvre le mode guillemets simples.
             * DEMARRER cree le mot meme s'il reste vide. */
            dans_sq = 1;
            DEMARRER();
        }
        else if (c == '"') {
            /* CAS 3 : un " ouvre ou ferme les guillemets doubles (dans_dq passe de 0 a 1, ou de 1 a
             * 0). Dedans, les espaces ne coupent plus les mots mais $ reste actif. */
            dans_dq = !dans_dq;
            DEMARRER();
        }
        else if (c == '\\' && ligne[i + 1] != '\0') {
            /* CAS 4 : l'antislash rend litteral le caractere suivant : on saute l'antislash (i++)
             * et on ecrit la lettre d'apres sans l'interpreter. */
            DEMARRER();
            i++;
            char un[2] = {ligne[i], '\0'};
            ecrire(travail, &pos, un);
        }
        else if ((c == ' ' || c == '\t') && !dans_dq) {
            /* CAS 5 : un espace ou une tabulation hors guillemets doubles SEPARE les mots. Si on
             * etait dans un mot, on le termine avec une fin de chaine ; sinon (espaces repetes) on
             * ne fait rien. */
            if (dans_mot) {
                travail[pos] = '\0';
                pos++;
                dans_mot = 0;
            }
        }
        else if ((c == '$' && ligne[i + 1] == '(') || c == '`') {
            /* CAS 6 : substitution de commande $(cmd) ou `cmd`. Etapes : 1) trouver la fin de
             * l'expression, 2) copier la commande dans sub, 3) l'executer avec substituer, 4)
             * recopier sa sortie dans les mots, 5) sauter l'expression. */
            /* $(cmd) ou `cmd` : on repere la fin, puis la sortie de cmd remplace l'expression. */
            char sub[1024];
            int j;
            int longueur;
            if (c == '`') {
                /* Etape 1, forme avec accents graves : on cherche le second accent grave (erreur
                 * s'il manque). */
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
                /* Etape 1, forme $( ) : on compte les parentheses ouvertes pour trouver la bonne
                 * parenthese fermante, ce qui permet les imbrications. */
                int profondeur = 1;
                j = i + 2;
                /* On avance jusqu'a la parenthese qui ferme le $( : profondeur compte les parentheses
                 * ouvertes, ce qui permet les imbrications comme $(say $(path)). */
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
                /* Etape 2 : on copie seulement la commande (pas le reste de la ligne) dans sub ;
                 * memcpy copie un nombre precis d'octets. */
                memcpy(sub, &ligne[i + 2], longueur);
            }
            /* sub contient maintenant la commande seule, terminee par une fin de chaine. */
            sub[longueur] = '\0';
            char sortie[1024];
            /* Etape 3 : execution de la commande (fork + tube) ; sortie recoit ce qu'elle a
             * affiche. */
            substituer(sub, sortie, sizeof(sortie));
            /* On recopie la sortie de la commande dans le mot courant ; hors guillemets,
             * un espace, une tabulation ou un retour a la ligne separent les mots (comme dans bash). */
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
            /* Etape 5 : j est juste apres l'expression ; avec le i++ de la boucle, la lecture
             * reprend apres elle. */
            i = j - 1;
        }
        else if (c == '$') {
            /* CAS 7 : variable $nom, ${nom}, $? ou $!. On prepare valeur (le texte a ecrire) et
             * dernier (indice du dernier caractere de la variable dans la ligne, pour la sauter
             * ensuite). */
            char nom[64];
            char special[16];
            char *valeur = NULL;
            int dernier = i;
            int trouve = 0;
            /* Forme ${nom} : le nom va jusqu'a l'accolade fermante (erreur s'il manque). */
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
                /* $? : code de retour de la derniere commande, converti en texte avec snprintf. */
                snprintf(special, sizeof(special), "%d", dernier_code);
                valeur = special;
                dernier = i + 1;
                trouve = 1;
            }
            else if (ligne[i + 1] == '!') {
                /* $! : pid de la derniere commande lancee en arriere-plan (valeur vide s'il n'y en
                 * a pas). */
                if (dernier_pid_bg != 0) {
                    snprintf(special, sizeof(special), "%d", dernier_pid_bg);
                    valeur = special;
                }
                dernier = i + 1;
                trouve = 1;
            }
            else if (isalnum((unsigned char)ligne[i + 1]) || ligne[i + 1] == '_') {
                /* Forme $nom : le nom est fait de lettres, chiffres ou _ ; on cherche sa fin, puis
                 * lire_var donne sa valeur. */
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
            /* Si c'etait bien une variable : on ecrit sa valeur (rien si elle n'est pas definie) et
             * on saute son nom (i = dernier). Sinon c'est un $ isole, ecrit tel quel. */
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
            /* CAS 8 : lettre ordinaire : on demarre un mot si besoin, puis on l'ecrit (un = la
             * lettre vue comme une petite chaine). */
            char un[2] = {c, '\0'};
            ecrire(travail, &pos, un);
        }
    }
    /* APRES LA BOUCLE : un guillemet reste ouvert est une erreur. */
    if (dans_sq || dans_dq) {
        msg_erreur("ocsh: guillemet non ferme\n");
        erreur = 1;
    }
    /* En cas d'erreur on renvoie -1 ; sinon on termine le dernier mot (fin de chaine). */
    if (erreur) {
        return -1;
    }
    if (dans_mot) {
        travail[pos] = '\0';
        pos++;
    }
    /* La liste de mots se termine par NULL, comme execvp l'attend. On renvoie le nombre de mots. */
    tab_mots[tab_mots_cpt] = NULL;
    return tab_mots_cpt;
}

/* ==================================================================
 * PARTIE 4 : JOBS ET COMMANDES INTERNES
 * table des jobs, attente, suggestions, aide, go/path/say/export/jobs/fg/bg
 * ================================================================== */

/* Enregistre un job (pid = chef du groupe, dernier = derniere commande) ; etat 1 = en cours, 2 = arrete. */
int ajouter_job(int pid, int dernier, const char *texte, int etat) {
    /* On cherche la premiere case libre de la table (etat 0). */
    for (int j = 0; j < MAX_JOBS; j++) {
        if (job_etat[j] == 0) {
            /* On remplit chaque colonne de la table pour ce job : pid du chef, pid de la derniere
             * commande, drapeaux, etat, puis le texte. */
            job_pid[j] = pid;
            job_dernier[j] = dernier;
            job_fg[j] = 0;
            job_fini[j] = 0;
            job_etat[j] = etat;
            /* snprintf copie le texte sans jamais depasser la taille du tableau. */
            snprintf(job_texte[j], sizeof(job_texte[j]), "%s", texte);
            /* On renvoie le numero du job (son indice dans la table). */
            return j;
        }
    }
    /* Table pleine : le job n'a pas pu etre enregistre. */
    return -1;
}

/* Cherche dans la table le job dont le chef de groupe a ce pid.
 * Renvoie son indice, ou -1 s'il n'existe pas. */
int trouver_job_pid(int pid) {
    for (int j = 0; j < MAX_JOBS; j++) {
        /* Case occupee (etat different de 0) ET dont le chef de groupe a ce pid. */
        if (job_etat[j] != 0 && job_pid[j] == pid) {
            return j;
        }
    }
    return -1;
}

/* Choisit le job vise par fg ou bg : celui donne en argument (fg 2 ou fg %2),
 * sinon le dernier job actif. Renvoie son indice, ou -1 s'il n'y en a pas. */
int choisir_job(char **tab_mots, int tab_mots_cpt) {
    /* Cas 1 : un argument est donne (fg 2 ou fg %2). */
    if (tab_mots_cpt >= 2) {
        char *arg = tab_mots[1];
        /* On ignore un eventuel % devant le numero. */
        if (arg[0] == '%') {
            arg++;
        }
        /* atoi convertit le texte en nombre ; les jobs sont affiches a partir de 1 mais stockes a
         * partir de 0. */
        int j = atoi(arg) - 1;
        if (j >= 0 && j < MAX_JOBS && job_etat[j] != 0) {
            return j;
        }
        return -1;
    }
    /* Cas 2 : pas d'argument : on prend le dernier job actif, en parcourant la table a l'envers. */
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
    /* BLOC 1 : jobs que sur_sigchld a deja marques termines : on affiche Done puis on libere la
     * case. */
    for (int j = 0; j < MAX_JOBS; j++) {
        if (job_etat[j] != 0 && job_fini[j]) {
            printf("%s[%d]+ Done%s\t%s\n", COUL(C_VERT), j + 1, COUL(C_RESET), job_texte[j]);
            job_etat[j] = 0;
            job_fini[j] = 0;
        }
    }
    /* BLOC 2 : on recolte sans bloquer les autres changements d'etat. -1 = n'importe quel fils ;
     * WUNTRACED signale aussi les fils arretes (Ctrl+Z). */
    while ((pid = waitpid(-1, &statut, WNOHANG | WUNTRACED)) > 0) {
        int j = trouver_job_pid(pid);
        if (j < 0) {
            continue;
        }
        /* Le job a ete arrete : etat 2 (Stopped). Sinon il est termine : Done, et la case est
         * liberee. */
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
    /* code = code de retour a renvoyer ; arret = numero du signal d'arret (Ctrl+Z) s'il y en a un ;
     * statut = rempli par waitpid. */
    int code = 0;
    int arret = 0;
    int statut = 0;
    /* MODE INTERACTIF : les processus sont dans un groupe, on attend tout le groupe avec -pgid. */
    if (interactif) {
        pid_t r;
        /* On attend chaque membre du groupe ; WUNTRACED nous reveille aussi si le groupe est arrete
         * par Ctrl+Z. */
        while ((r = waitpid(-pgid, &statut, WUNTRACED)) > 0) {
            if (WIFSTOPPED(statut)) {
                /* Quel signal a arrete le groupe (SIGTSTP pour Ctrl+Z). */
                arret = WSTOPSIG(statut);
                break;
            }
            /* Le code de retour d'un pipeline est celui de sa derniere commande. */
            if (r == dernier) {
                code = code_de(statut);
            }
            /* Si un processus a ete tue par Ctrl+C, on leve le drapeau interrompu pour arreter
             * aussi un script en cours. */
            if (WIFSIGNALED(statut) && WTERMSIG(statut) == SIGINT) {
                interrompu = 1;
            }
        }
        /* Le job est fini ou arrete : on rend le terminal au shell (a son propre groupe). */
        tcsetpgrp(STDIN_FILENO, getpgrp());
    }
    else {
        /* MODE SCRIPT : pas de groupe, on attend chaque processus par son pid. */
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
    /* BLOC FINAL : mise a jour de la table des jobs. */
    int j = trouver_job_pid(pgid);
    /* Le job a ete arrete par Ctrl+Z : on l'enregistre (ou on le met a jour) avec l'etat 2, on
     * affiche Stopped et on renvoie 128 + numero du signal. */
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
    /* Fin normale : le job est termine, on libere sa case dans la table. */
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
/* d[i][j] = nombre minimal de modifications pour passer des i premieres lettres de a
 * aux j premieres lettres de b (algorithme de Damerau-Levenshtein). */
int distance(const char *a, const char *b) {
    int la = strlen(a);
    int lb = strlen(b);
    /* Mots trop longs : on renvoie une grande distance (le tableau d fait 31 x 31). */
    if (la > 30 || lb > 30) {
        return 99;
    }
    int d[31][31];
    for (int i = 0; i <= la; i++) {
        /* Cas de base : pour passer d'un mot de i lettres au mot vide, il faut i suppressions. */
        d[i][0] = i;
    }
    for (int j = 0; j <= lb; j++) {
        /* Et du mot vide a un mot de j lettres, j insertions. */
        d[0][j] = j;
    }
    /* On remplit le tableau case par case. */
    for (int i = 1; i <= la; i++) {
        for (int j = 1; j <= lb; j++) {
            /* Remplacement : cout 0 si les lettres sont egales, 1 sinon. On prend le minimum entre
             * suppression, insertion et remplacement, puis l'echange de deux lettres voisines (ex. sl pour ls). */
            int cout = (a[i - 1] == b[j - 1]) ? 0 : 1;
            /* m = meilleure valeur trouvee. On commence par la suppression d'une lettre. */
            int m = d[i - 1][j] + 1;
            /* Insertion d'une lettre. */
            if (d[i][j - 1] + 1 < m) {
                m = d[i][j - 1] + 1;
            }
            /* Remplacement d'une lettre (cout vaut 0 si elles sont deja egales). */
            if (d[i - 1][j - 1] + cout < m) {
                m = d[i - 1][j - 1] + cout;
            }
            /* Echange de deux lettres voisines (ex. sl au lieu de ls) : une seule modification. */
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1] && d[i - 2][j - 2] + 1 < m) {
                m = d[i - 2][j - 2] + 1;
            }
            /* On garde le minimum. */
            d[i][j] = m;
        }
    }
    /* La derniere case contient la distance entre les deux mots entiers. */
    return d[la][lb];
}

/* Commande connue la plus proche de nom (ou NULL si aucune n'est assez proche). */
const char *suggestion(const char *nom) {
    /* Tolerance : 1 faute pour un mot court (3 lettres ou moins), 2 pour un mot plus long. */
    int seuil = (strlen(nom) <= 3) ? 1 : 2;
    /* On garde la commande connue la plus proche trouvee jusqu'ici. */
    const char *meilleure = NULL;
    int meilleure_distance = seuil + 1;
    /* On compare le mot aux commandes d'ocsh, puis (boucle suivante) aux commandes Unix courantes. */
    for (int k = 0; commandes_ocsh[k] != NULL; k++) {
        int dist = distance(nom, commandes_ocsh[k]);
        /* Plus proche que la meilleure trouvee jusqu'ici : on la retient. */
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
    /* NULL si aucune commande n'est assez proche. */
    return meilleure;
}

/* Message "commande introuvable", avec une suggestion si un nom proche existe. */
void cmd_introuvable(const char *nom) {
    /* Le message est avec ou sans suggestion selon qu'une commande proche existe. */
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

/* Affiche une ligne d'aide : la commande en cyan, alignee sur 22 colonnes, puis sa description. */
void ligne_aide(const char *cmd, const char *desc) {
    printf("  %s%s%s", COUL(C_CYAN), cmd, COUL(C_RESET));
    /* On complete avec des espaces pour que les descriptions soient alignees a la colonne 22. */
    for (int k = strlen(cmd); k < 22; k++) {
        putchar(' ');
    }
    printf("%s\n", desc);
}

/* Un nom de variable doit commencer par une lettre ou _, puis contenir lettres, chiffres ou _.
 * Renvoie 1 si le nom est valide, 0 sinon. */
int nom_valide(const char *nom) {
    /* Le premier caractere doit etre une lettre ou _ (isalpha vient de ctype.h). */
    if (!(isalpha((unsigned char)nom[0]) || nom[0] == '_')) {
        return 0;
    }
    /* Les suivants : lettres, chiffres ou _ (isalnum). */
    for (int k = 1; nom[k] != '\0'; k++) {
        if (!(isalnum((unsigned char)nom[k]) || nom[k] == '_')) {
            return 0;
        }
    }
    return 1;
}

/* Vrai si le mot a la forme nom=valeur (un = qui n'est pas en premiere position
 * et un nom valide avant lui). */
int est_affectation(const char *mot) {
    /* strchr cherche le premier = dans le mot (NULL s'il n'y en a pas). Il ne doit pas etre en
     * premiere position. */
    const char *egal = strchr(mot, '=');
    if (egal == NULL || egal == mot) {
        return 0;
    }
    char nom[64];
    /* Longueur du nom = nombre de caracteres avant le =. */
    int longueur = egal - mot;
    if (longueur > 63) {
        return 0;
    }
    /* On copie la partie avant le = pour verifier que c'est un nom valide. */
    memcpy(nom, mot, longueur);
    nom[longueur] = '\0';
    return nom_valide(nom);
}

/* Vrai si la commande est interne (executee par le shell lui-meme, sans fork). */
int est_interne(char **tab_mots, int tab_mots_cpt) {
    /* Commandes executees par le shell lui-meme, sans fork. */
    char *noms[] = {"quit", "path", "go", "say", "osinfo", "info", "past", "export", "jobs", "fg", "bg"};
    for (int k = 0; k < 11; k++) {
        if (strcmp(tab_mots[0], noms[k]) == 0) {
            return 1;
        }
    }
    /* nom=valeur seul sur la ligne : c'est aussi une commande interne (creation de variable). */
    if (tab_mots_cpt == 1 && est_affectation(tab_mots[0])) {
        return 1;
    }
    return 0;
}

/* Execute une commande interne ; renvoie son code, ou -1 si ce n'en est pas une. */
int executer_interne(char **tab_mots, int tab_mots_cpt) {
    /* Chaque commande interne est un cas de la chaine if / else if ci-dessous. code = valeur de
     * retour (0 = succes). */
    char dossier[1024];
    int code = 0;
    if (strcmp(tab_mots[0], "quit") == 0) {
        /* quit : on demande l'arret ; la boucle principale de main s'arretera. */
        quitter_demande = 1;
    }
    else if (strcmp(tab_mots[0], "path") == 0) {
        /* path : affiche le dossier courant (getcwd) en bleu. */
        getcwd(dossier, sizeof(dossier));
        printf("%s%s%s\n", COUL(C_BLEU), dossier, COUL(C_RESET));
    }
    else if (strcmp(tab_mots[0], "go") == 0) {
        /* go : change de dossier avec chdir. Elle doit etre interne : un fils qui changerait de
         * dossier ne changerait pas celui du shell. */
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
        /* say : affiche ses arguments separes par des espaces (comme echo). */
        for (int i = 1; i < tab_mots_cpt; i++) {
            if (i > 1) {
                printf(" ");
            }
            printf("%s", tab_mots[i]);
        }
        printf("\n");
    }
    else if (strcmp(tab_mots[0], "osinfo") == 0) {
        /* osinfo : affiche le nom du cours. */
        printf("%sSystèmes d'Exploitation%s -- UIR/ESIN\n", COUL(C_CYAN), COUL(C_RESET));
    }
    else if (strcmp(tab_mots[0], "info") == 0) {
        /* info : affiche l'aide, section par section. */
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
        /* past : affiche l'historique des commandes tapees, numerote. */
        for(int i=0;i<nb_hist;i++){
            printf("%s%d%s  %s\n", COUL(C_GRIS), i + 1, COUL(C_RESET), historique[i]);
        }
    }
    else if (strcmp(tab_mots[0], "export") == 0) {
        /* export : cree eventuellement la variable (nom=valeur), puis la copie dans l'environnement
         * avec setenv pour que les programmes lances la voient. */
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
        /* nom=valeur : on coupe le mot au = et on cree ou modifie la variable avec definir_var. */
        char *egal = strchr(tab_mots[0], '=');
        *egal = '\0';
        if (definir_var(tab_mots[0], egal + 1) == -1) {
            code = 1;
        }
    }
    else if (strcmp(tab_mots[0], "jobs") == 0) {
        /* jobs : liste les cases non libres de la table des jobs : numero, pid, etat (Running en
         * vert, Stopped en jaune) et commande. */
        for (int j = 0; j < MAX_JOBS; j++) {
            if (job_etat[j] != 0) {
                printf("%s[%d]%s\t%d\t%s%s%s\t%s\n", COUL(C_GRAS), j + 1, COUL(C_RESET), job_pid[j], job_etat[j] == 1 ? COUL(C_VERT) : COUL(C_JAUNE), job_etat[j] == 1 ? "Running" : "Stopped", COUL(C_RESET), job_texte[j]);
            }
        }
    }
    else if (strcmp(tab_mots[0], "fg") == 0) {
        /* fg : ramene un job au premier plan. Etapes : choisir le job, lui donner le terminal, le
         * relancer avec SIGCONT, puis l'attendre. */
        int j = choisir_job(tab_mots, tab_mots_cpt);
        if (j < 0) {
            msg_erreur("fg: pas de tel job\n");
            code = 1;
        }
        else {
            printf("%s\n", job_texte[j]);
            fflush(stdout);
            /* On marque le job comme attendu au premier plan : sur_sigchld ne doit plus y toucher. */
            job_fg[j] = 1;
            job_etat[j] = 1;
            /* fg : on donne le terminal au groupe du job (tcsetpgrp), puis SIGCONT le relance s'il etait
             * arrete. kill avec un pid negatif vise tout le groupe, donc toute la chaine de pipes. */
            if (interactif) {
                tcsetpgrp(STDIN_FILENO, job_pid[j]);
            }
            /* SIGCONT relance le job s'il etait arrete : d'abord le chef, puis tout le groupe (pid
             * negatif). */
            kill(job_pid[j], SIGCONT);
            kill(-job_pid[j], SIGCONT);
            /* On attend le job ; si Ctrl+Z l'arrete a nouveau, attendre_groupe le remet a l'etat 2. */
            code = attendre_groupe(job_pid[j], job_dernier[j], NULL, 0, job_texte[j]);
        }
    }
    else if (strcmp(tab_mots[0], "bg") == 0) {
        /* bg : relance un job arrete en arriere-plan (SIGCONT), sans lui donner le terminal et sans
         * l'attendre. */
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
        /* Ce n'est pas une commande interne. */
        return -1;
    }
    return code;
}

/* ==================================================================
 * PARTIE 5 : executer_pipeline() ET executer_ligne()
 * alias, redirections, pipes a -> b -> c, arriere-plan, fork/exec
 * ================================================================== */

#define MAX_ETAPES 16

/* Dans un fils : ouvre un fichier et le branche sur le descripteur fd (0 = lecture, sinon ecriture). */
void brancher_fichier(const char *fichier, int ecriture, int ajout, int fd) {
    /* Mode d'ouverture : lecture seule par defaut. */
    int flags = O_RDONLY;
    if (ecriture) {
        /* Ecriture : on cree le fichier s'il n'existe pas, puis on ajoute a la fin (>>) ou on le
         * vide d'abord (>). */
        flags = O_WRONLY | O_CREAT | (ajout ? O_APPEND : O_TRUNC);
    }
    /* 0644 = droits donnes au fichier s'il est cree (lecture et ecriture pour le proprietaire,
     * lecture pour les autres). */
    int ouvert = open(fichier, flags, 0644);
    if (ouvert == -1) {
        erreur_sys(fichier);
        _exit(1);
    }
    /* fd (0 ou 1) pointe maintenant vers le fichier : la commande lira ou ecrira dedans sans le
     * savoir. */
    dup2(ouvert, fd);
    /* Le descripteur d'origine ne sert plus. */
    close(ouvert);
}

/* Execute a -> b -> c ... : un fils par commande, relies par des pipes, tous dans le meme groupe de
 * processus (donc Ctrl+C, Ctrl+Z, jobs, fg et bg marchent pour tout le pipeline).
 * Chaque etape peut avoir ses propres redirections (< pour la premiere, > ou >> pour la derniere). */
int executer_pipeline(char **mots, int nb, int arriere_plan, const char *texte) {
    char *alias[]  = {"list", "show", "copy", "move", "del", "newdir", "newfile"};
    char *reelle[] = {"ls",   "cat",  "cp",   "mv",   "rm",  "mkdir",  "touch"};
    /* Tableaux indexes par numero d'etape k : etape[k] = mots de la commande k, entree[k] et
     * sortie[k] = fichiers de redirection, ajout[k] = 1 pour >>, nb_mots[k] = nombre de mots. */
    char **etape[MAX_ETAPES];
    char *entree[MAX_ETAPES];
    char *sortie[MAX_ETAPES];
    int ajout[MAX_ETAPES];
    int nb_mots[MAX_ETAPES];
    /* BLOC 1 : on coupe la ligne en etapes a chaque -> (le symbole du pipe dans ocsh). Le -> est
     * remplace par NULL pour terminer chaque commande. */
    int n_etapes = 1;
    etape[0] = mots;
    for (int i = 0; i < nb; i++) {
        if (strcmp(mots[i], "->") == 0) {
            if (n_etapes >= MAX_ETAPES) {
                msg_erreur("ocsh: trop de commandes dans le pipe (maximum %d)\n", MAX_ETAPES);
                return 2;
            }
            mots[i] = NULL;
            /* L'etape suivante commence juste apres le ->. */
            etape[n_etapes] = mots + i + 1;
            n_etapes++;
        }
    }
    /* Pour chaque etape : repere ses redirections, les retire des arguments, remplace l'alias. */
    for (int k = 0; k < n_etapes; k++) {
        /* BLOC 2 : pour chaque etape, on repere < > >>, on les retire de la liste d'arguments et on
         * remplace l'alias (list devient ls, etc.). */
        char **m = etape[k];
        entree[k] = NULL;
        sortie[k] = NULL;
        ajout[k] = 0;
        int ecrit = 0;
        for (int i = 0; m[i] != NULL; i++) {
            if (strcmp(m[i], "<") == 0 || strcmp(m[i], ">") == 0 || strcmp(m[i], ">>") == 0) {
                /* Une redirection doit etre suivie d'un nom de fichier. */
                if (m[i + 1] == NULL) {
                    msg_erreur("ocsh: erreur de syntaxe : nom de fichier manquant apres une redirection\n");
                    return 2;
                }
                if (m[i][0] == '<') {
                    entree[k] = m[i + 1];
                }
                else {
                    sortie[k] = m[i + 1];
                    /* Pour >> le deuxieme caractere est > (ajout = 1) ; pour > seul, ajout = 0. */
                    ajout[k] = (m[i][1] == '>');
                }
                i++;
            }
            else {
                /* Mot ordinaire : on le recopie en le tassant vers le debut (les redirections
                 * disparaissent des arguments). */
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

    /* BLOC 3 : lancement. Un fils par etape, relies par des tubes. pids = pids des fils ; pgid =
     * groupe commun ; lecture = bout de lecture du tube precedent (-1 s'il n'y en a pas). */
    pid_t pids[MAX_ETAPES];
    int lances = 0;
    pid_t pgid = 0;
    int lecture = -1;
    fflush(stdout);
    for (int k = 0; k < n_etapes; k++) {
        /* tube[0] et tube[1] = bouts du tube entre cette etape et la suivante (-1 = pas de tube
         * pour la derniere etape). */
        int tube[2] = {-1, -1};
        /* Un tube entre cette etape et la suivante (pas pour la derniere etape). */
        if (k < n_etapes - 1 && pipe(tube) == -1) {
            erreur_sys("pipe");
            break;
        }
        /* On cree le fils de l'etape k. */
        pid_t pid = fork();
        /* --- Code du FILS : il se branche sur les tubes et les fichiers, puis devient la commande.
         * --- */
        if (pid == 0) {
            if (interactif) {
                /* Tous les fils de la chaine sont dans le meme groupe de processus : le premier cree le groupe
                 * (pgid vaut 0 puis son pid), les suivants le rejoignent. Ctrl+C et Ctrl+Z visent donc toute la chaine. */
                setpgid(0, pgid);
                if (k == 0 && !arriere_plan) {
                    tcsetpgrp(STDIN_FILENO, getpid());
                }
            }
            if (lecture != -1) {
                /* Entree de cette etape = bout de lecture du tube precedent (la sortie de l'etape d'avant). */
                dup2(lecture, STDIN_FILENO);
                close(lecture);
            }
            if (tube[1] != -1) {
                /* Sortie de cette etape = bout d'ecriture du nouveau tube (vers l'etape suivante). */
                dup2(tube[1], STDOUT_FILENO);
                close(tube[0]);
                close(tube[1]);
            }
            /* Redirections de cette etape : < branche l'entree sur un fichier, > ou >> la sortie.
             * Elles passent apres les tubes, donc elles l'emportent. */
            if (entree[k] != NULL) {
                brancher_fichier(entree[k], 0, 0, STDIN_FILENO);
            }
            if (sortie[k] != NULL) {
                brancher_fichier(sortie[k], 1, ajout[k], STDOUT_FILENO);
            }
            /* Commande interne dans un pipe : le fils l'execute lui-meme (pas d'execvp) puis se
             * termine avec son code. */
            if (est_interne(etape[k], nb_mots[k])) {
                int r = executer_interne(etape[k], nb_mots[k]);
                fflush(stdout);
                _exit(r < 0 ? 1 : r);
            }
            /* Le shell ignore ces signaux et le fils les herite : on remet le comportement normal
             * avant d'executer le programme. */
            signal(SIGINT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);
            signal(SIGTTIN, SIG_DFL);
            signal(SIGTTOU, SIG_DFL);
            /* Le fils devient le programme demande. execvp ne revient que s'il echoue. */
            execvp(etape[k][0], etape[k]);
            /* execvp a echoue : ENOENT = commande inconnue (on propose une suggestion), sinon autre
             * erreur systeme. Le fils se termine avec le code 127. */
            if (errno == ENOENT) {
                cmd_introuvable(etape[k][0]);
            }
            else {
                erreur_sys(etape[k][0]);
            }
            _exit(127);
        }
        /* --- Code du PERE. --- Si fork a echoue : on affiche l'erreur et on referme le tube. */
        if (pid < 0) {
            erreur_sys("fork");
            if (tube[0] != -1) {
                close(tube[0]);
                close(tube[1]);
            }
            break;
        }
        /* Le premier fils devient chef du groupe : son pid sert de numero de groupe a tous les
         * suivants. */
        if (pgid == 0) {
            pgid = pid;
        }
        /* Le pere appelle aussi setpgid : on ne sait pas qui, du pere ou du fils, s'execute en premier,
         * donc les deux le font pour eviter une course (race condition). */
        if (interactif) {
            setpgid(pid, pgid);
        }
        /* On memorise ce fils. */
        pids[lances] = pid;
        lances++;
        if (lecture != -1) {
            close(lecture);
        }
        /* Le pere ferme le bout d'ecriture : seul le fils doit le garder, sinon le lecteur n'aurait jamais de fin de fichier.
         * Il garde seulement le bout de lecture pour l'etape suivante. */
        if (tube[1] != -1) {
            close(tube[1]);
        }
        /* Pour l'etape suivante : son entree sera ce bout de lecture. */
        lecture = tube[0];
    }
    if (lecture != -1) {
        close(lecture);
    }
    /* BLOC 4 : fin du lancement. Aucun fils lance : echec. */
    if (lances == 0) {
        return 1;
    }
    /* Arriere-plan (&) : on enregistre le job, on affiche [numero] pid, on ne l'attend pas, et $!
     * recoit le pid de la derniere commande. */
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
        /* Premier plan : on donne le terminal au groupe du pipeline. */
        tcsetpgrp(STDIN_FILENO, pgid);
    }
    /* Premier plan : on attend toute la chaine. Le code de la derniere commande devient $?. */
    return attendre_groupe(pgid, pids[lances - 1], pids, lances, texte);
}

/* Execute une ligne : alias, redirections, pipe ->, commande interne ou fork + execvp.
 * Renvoie le code de retour (aussi memorise dans $?). */
int executer_ligne(char *ligne) {
    /* travail = zone ou decouper ecrit les mots ; tab_mots = adresses de ces mots (64 au maximum). */
    char travail[2048];
    char *tab_mots[64];
    int code = 0;
    /* BLOC 1 : decoupage de la ligne en mots. -1 = erreur de syntaxe (guillemet ou parenthese non
     * ferme) : code 2. */
    int tab_mots_cpt = decouper(ligne, travail, tab_mots);
    if (tab_mots_cpt < 0) {
        dernier_code = 2;
        return 2;
    }
    /* Ligne vide : on ne modifiera pas $?. */
    int vide = (tab_mots_cpt == 0);
    /* BLOC 2 : on garde le texte de la commande, sans le & final, pour l'afficher dans la liste des
     * jobs. */
    char texte[256];
    snprintf(texte, sizeof(texte), "%s", ligne);
    int lt = strlen(texte);
    while (lt > 0 && (texte[lt - 1] == '&' || texte[lt - 1] == ' ' || texte[lt - 1] == '\t')) {
        lt--;
        texte[lt] = '\0';
    }
    /* BLOC 3 : un & en dernier mot signifie arriere-plan ; on le retire de la liste. */
    int arriere_plan = 0;
    if (tab_mots_cpt > 0 && strcmp(tab_mots[tab_mots_cpt - 1], "&") == 0) {
        arriere_plan = 1;
        tab_mots[tab_mots_cpt - 1] = NULL;
        tab_mots_cpt--;
    }
    char *alias[]  = {"list", "show", "copy", "move", "del", "newdir", "newfile"};
    char *reelle[] = {"ls",   "cat",  "cp",   "mv",   "rm",  "mkdir",  "touch"};

    /* BLOC 4 : alias. list, show, copy, move, del, newdir, newfile sont remplaces par ls, cat, cp,
     * mv, rm, mkdir, touch (list ajoute en plus --color=auto). */
    if (tab_mots_cpt > 0) {
        for (int i = 0; i < 7; i++) {
            if (strcmp(tab_mots[0], alias[i]) == 0) {
                tab_mots[0] = reelle[i];
                if (i == 0 && tab_mots_cpt < 63) {
                    /* On decale les mots d'un cran vers la droite (en partant de la fin pour ne rien ecraser)
                     * afin de faire de la place a l'option --color=auto en deuxieme position. */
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

    /* BLOC 5 : on cherche un -> (le pipe). pos_pipe = sa position, ou -1 s'il n'y en a pas. */
    int pos_pipe = -1;
    for (int i = 0; i < tab_mots_cpt; i++) {
        if (strcmp(tab_mots[i], "->") == 0) {
            pos_pipe = i;
            break;
        }
    }

    /* BLOC 6 : redirections. fichier_sortie et fichier_entree = fichiers vises par > >> et < ;
     * ajout = 1 pour >> ; coupe = position de la premiere redirection. */
    char *fichier_sortie = NULL;
    char *fichier_entree = NULL;
    int ajout = 0;
    int coupe = -1;

    /* On parcourt les mots a la recherche de >, >> et <. */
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

    /* Redirection sans nom de fichier : erreur de syntaxe (code 2). */
    if (erreur_redir) {
        msg_erreur("ocsh: erreur de syntaxe : nom de fichier manquant apres une redirection\n");
        dernier_code = 2;
        return 2;
    }

    /* Sans pipe, on coupe la liste de mots avant la premiere redirection : execvp ne doit recevoir
     * ni le > ni le nom du fichier. */
    if (coupe != -1 && pos_pipe == -1) {
        tab_mots[coupe] = NULL;
        tab_mots_cpt = coupe;
    }

    /* BLOC 7 : execution. Trois cas : pipeline, commande interne, ou programme externe (fork +
     * execvp). */
    if (tab_mots_cpt > 0) {
        if (pos_pipe != -1) {
            /* Cas 1 : pipeline a -> b -> c : executer_pipeline s'en charge. */
            code = executer_pipeline(tab_mots, tab_mots_cpt, arriere_plan, texte);
        }
        else if (est_interne(tab_mots, tab_mots_cpt)) {
            /* Cas 2 : commande interne, executee dans le shell lui-meme (pas de fork). Si elle est
             * redirigee, on branche temporairement la sortie sur le fichier. */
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
                    /* Commande interne redirigee : on sauvegarde l'ecran (dup), on branche la sortie sur le fichier (dup2),
                     * on execute, puis on remet l'ecran. Sans cette restauration, tout ce qui suit irait dans le fichier. */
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
            /* Cas 3 : programme externe. Le fils deviendra le programme (execvp) pendant que le
             * shell attend. */
            pid_t pid_f = fork();
            /* --- Code du FILS : nouveau groupe, redirections, puis execvp. --- */
            if (pid_f == 0) {
                if (interactif) {
                    /* Le fils devient chef d'un nouveau groupe : Ctrl+C et Ctrl+Z ne visent que lui, pas le shell. */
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
                    /* Entree standard = le fichier de la redirection <. */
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
                    /* Sortie standard = le fichier de la redirection > ou >>. */
                    dup2(fd, STDOUT_FILENO);
                    close(fd);
                }
                /* Les signaux du terminal retrouvent leur effet normal dans le fils. */
                signal(SIGINT,SIG_DFL);
                signal(SIGTSTP, SIG_DFL);
                signal(SIGTTIN, SIG_DFL);
                signal(SIGTTOU, SIG_DFL);
                /* Le fils devient le programme demande ; execvp ne revient que s'il echoue. */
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
                /* --- Code du PERE : il range le job, puis l'attend (premier plan) ou continue
                 * (arriere-plan). --- */
                if (interactif) {
                    /* Le pere cree aussi le groupe : on ne sait pas qui, du pere ou du fils,
                     * s'execute le premier (course evitee). */
                    setpgid(pid_f, pid_f);
                }
                if (arriere_plan == 1) {
                    /* Arriere-plan : on enregistre le job (etat 1) et on affiche [numero] pid. */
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
                    /* Premier plan : on attend le fils ; code = son code de retour (ou 128 + n s'il
                     * est arrete ou tue). */
                    code = attendre_groupe(pid_f, pid_f, &pid_f, 1, texte);
                }
            }
            else {
                erreur_sys("fork");
                code = 1;
            }
        }
    }
    /* BLOC 8 : $? prend le code de la commande (sauf pour une ligne vide). */
    if (!vide) {
        dernier_code = code;
    }
    return code;
}

/* ==================================================================
 * PARTIE 6 : MODE SCRIPT
 * executer_bloc() : if, while, for ; chargement et lancement des scripts
 * ================================================================== */

/* Vrai si l'instruction s commence par le mot-cle kw (if, while, then...).
 * On exige une fin de mot derriere : "if" est reconnu mais pas "iffy". */
int mot_cle(const char *s, const char *kw) {
    int l = strlen(kw);
    /* Deux conditions : 1) s commence par kw (strncmp compare les l premiers caracteres) ; 2) le
     * mot s'arrete la : fin de chaine, espace ou tabulation. Donc "if" est reconnu mais pas "iffy". */
    return strncmp(s, kw, l) == 0 && (s[l] == '\0' || s[l] == ' ' || s[l] == '\t');
}

/* Une instruction ouvre un bloc si elle commence par if, while ou for. */
int est_ouvrant(const char *s) {
    return mot_cle(s, "if") || mot_cle(s, "while") || mot_cle(s, "for");
}

/* Une instruction ferme un bloc si c'est fi ou done. */
int est_fermant(const char *s) {
    return mot_cle(s, "fi") || mot_cle(s, "done");
}

/* Cherche le fi ou done qui correspond a l'ouvrant d'indice i.
 * On compte la profondeur d'imbrication : chaque ouvrant l'augmente, chaque fermant la diminue,
 * et le bon fermant est celui qui la ramene a 0. Renvoie son indice, ou -1. */
int trouver_fermeture(char **st, int i, int fin) {
    /* niveau = profondeur d'imbrication : +1 a chaque if / while / for, -1 a chaque fi / done. */
    int niveau = 0;
    for (int k = i; k < fin; k++) {
        if (est_ouvrant(st[k])) {
            niveau++;
        }
        else if (est_fermant(st[k])) {
            niveau--;
            /* Retour a 0 : c'est le fermant qui correspond a l'ouvrant de depart. */
            if (niveau == 0) {
                return k;
            }
        }
    }
    return -1;
}

/* Cherche then, else ou do entre debut et fin, mais seulement au niveau 0,
 * c'est-a-dire pas dans un bloc imbrique. Renvoie son indice, ou -1. */
int trouver_niveau(char **st, int debut, int fin, const char *kw) {
    int niveau = 0;
    for (int k = debut; k < fin; k++) {
        if (est_ouvrant(st[k])) {
            niveau++;
        }
        else if (est_fermant(st[k])) {
            niveau--;
        }
        /* On ne retient le mot cherche que s'il est au niveau 0, c'est-a-dire hors des blocs
         * imbriques. */
        else if (niveau == 0 && mot_cle(st[k], kw)) {
            return k;
        }
    }
    return -1;
}

/* Execute la condition d'un if ou d'un while : le texte qui suit le mot-cle sur la meme ligne,
 * puis les instructions separees jusqu'a then ou do. Le code de la derniere donne le resultat. */
int executer_condition(char **st, int i, int longueur_mot, int mot_fin) {
    /* reste = ce qui suit le mot if ou while sur la meme ligne (on saute le mot-cle et les
     * espaces). */
    char *reste = st[i] + longueur_mot;
    while (*reste == ' ' || *reste == '\t') {
        reste++;
    }
    int code = 0;
    /* La condition peut etre ecrite sur la meme ligne que le mot-cle... */
    if (*reste != '\0') {
        code = executer_ligne(reste);
    }
    /* ...et aussi sur les lignes suivantes, jusqu'a then ou do. Le code de la derniere donne le
     * resultat (0 = vrai). */
    if (mot_fin > i + 1) {
        code = executer_bloc(st, i + 1, mot_fin);
    }
    return code;
}

/* Execute les instructions st[debut..fin-1] ; gere if, while et for (recursif pour l'imbrication). */
int executer_bloc(char **st, int debut, int fin) {
    int code = 0;
    /* i parcourt les instructions. On s'arrete aussi si quit ou Ctrl+C (interrompu) est demande. */
    int i = debut;
    while (i < fin && !quitter_demande && !interrompu) {
        if (mot_cle(st[i], "if")) {
            /* IF : on repere fi, then et else (au meme niveau), on evalue la condition, puis on
             * execute la bonne branche. */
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
            /* Condition : un code 0 veut dire vrai (comme dans un shell Unix). */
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
            /* On reprend apres le fi. */
            i = fi + 1;
        }
        else if (mot_cle(st[i], "while")) {
            /* WHILE : tant que la condition renvoie 0, on rejoue le corps (entre do et done). */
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
            /* FOR : for var in a b c ... do ... done. La variable prend chaque valeur a tour de
             * role. */
            int fini = trouver_fermeture(st, i, fin);
            if (fini < 0) {
                msg_erreur("ocsh: 'done' manquant\n");
                return 2;
            }
            int faire = trouver_niveau(st, i + 1, fini, "do");
            char travail_for[2048];
            char *mots[64];
            /* On decoupe la ligne for en mots : mots[1] = nom de la variable, mots[2] doit etre in,
             * mots[3...] = les valeurs. */
            int nb = decouper(st[i], travail_for, mots);
            if (faire < 0 || nb < 3 || strcmp(mots[2], "in") != 0) {
                msg_erreur("ocsh: erreur de syntaxe dans 'for'\n");
                return 2;
            }
            for (int k = 3; k < nb && !quitter_demande && !interrompu; k++) {
                /* La variable prend la valeur courante, puis on execute le corps. */
                definir_var(mots[1], mots[k]);
                code = executer_bloc(st, faire + 1, fini);
            }
            i = fini + 1;
        }
        else if (est_fermant(st[i]) || mot_cle(st[i], "then") || mot_cle(st[i], "else") || mot_cle(st[i], "do")) {
            /* Un fi, done, then, else ou do isole est une erreur de syntaxe. */
            msg_erreur("ocsh: erreur de syntaxe pres de '%s'\n", st[i]);
            return 2;
        }
        else {
            /* Instruction simple : on l'execute avec executer_ligne. */
            code = executer_ligne(st[i]);
            i++;
        }
    }
    return code;
}

char *stmts[2048];
int nb_stmts = 0;

/* Range une instruction dans stmts apres l'avoir nettoyee (espaces de debut et de fin).
 * Les mots then, do et else sont stockes seuls ; ce qui les suit devient une autre instruction. */
void ajouter_stmt(char *texte) {
    /* Nettoyage : on enleve les espaces au debut, puis (boucle suivante) a la fin. */
    while (*texte == ' ' || *texte == '\t') {
        texte++;
    }
    int l = strlen(texte);
    while (l > 0 && (texte[l - 1] == ' ' || texte[l - 1] == '\t' || texte[l - 1] == '\r')) {
        l--;
        texte[l] = '\0';
    }
    /* Ligne vide ou commentaire (#) : ignoree. */
    if (l == 0 || texte[0] == '#') {
        return;
    }
    /* then, do et else sont stockes seuls ; ce qui les suit sur la meme ligne devient une autre
     * instruction (appel recursif). */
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
        /* Instruction normale : on en garde une copie (a liberer avec free plus tard). */
        stmts[nb_stmts] = strdup(texte);
        nb_stmts++;
    }
}

/* Coupe une ligne de script sur les ; (hors guillemets et parentheses) en instructions. */
void decouper_ligne_script(char *ligne) {
    /* On coupe la ligne a chaque ; qui n'est ni entre guillemets ni dans des parentheses. dq et sq
     * = dans des "..." ou des '...' ; par = niveau de parentheses. */
    int debut = 0;
    int dq = 0;
    int sq = 0;
    int par = 0;
    for (int i = 0; ; i++) {
        char c = ligne[i];
        /* Antislash : le caractere suivant est litteral, on le saute. */
        if (c == '\\' && ligne[i + 1] != '\0') {
            i++;
            continue;
        }
        /* Fin de ligne ou ; de separation : on termine l'instruction et on la range avec
         * ajouter_stmt. */
        if (c == '\0' || (c == ';' && !dq && !sq && par == 0)) {
            ligne[i] = '\0';
            ajouter_stmt(ligne + debut);
            if (c == '\0') {
                break;
            }
            debut = i + 1;
            continue;
        }
        /* Suivi des guillemets et des parentheses, pour ne pas couper un ; qui est a l'interieur. */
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

/* Libere la memoire des instructions (copies faites par strdup) et remet le compteur a zero. */
void liberer_stmts() {
    for (int i = 0; i < nb_stmts; i++) {
        free(stmts[i]);
    }
    nb_stmts = 0;
}

/* Profondeur d'imbrication des blocs stockes. Un resultat different de 0 signifie qu'un bloc est reste ouvert. */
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
    /* On ouvre le fichier script en lecture ; code 127 si on ne peut pas l'ouvrir. */
    FILE *f = fopen(chemin, "r");
    if (f == NULL) {
        erreur_sys(chemin);
        return 127;
    }
    char tampon[1024];
    /* BLOC 1 : on lit tout le fichier, ligne par ligne, et on la transforme en instructions
     * (stmts). */
    while (fgets(tampon, sizeof(tampon), f) != NULL) {
        tampon[strcspn(tampon, "\n")] = '\0';
        decouper_ligne_script(tampon);
    }
    fclose(f);
    /* BLOC 2 : on execute toutes les instructions ; le code du script est celui de la derniere. */
    int code = executer_bloc(stmts, 0, nb_stmts);
    liberer_stmts();
    return code;
}

/* ==================================================================
 * PARTIE 7 : COMPLETION, BANNIERE ET main()
 * completion avec Tab, message d'accueil, .ocshrc, boucle principale, prompt
 * ================================================================== */

#ifdef USE_READLINE
/* Generateur de completion : renvoie, a chaque appel, une commande ocsh qui commence par texte. */
char *generateur_commandes(const char *texte, int etat) {
    /* static : ces valeurs sont conservees entre deux appels (readline rappelle le generateur
     * jusqu'a recevoir NULL). */
    static int k;
    static int longueur;
    /* etat == 0 : premier appel pour ce texte, on repart du debut de la liste. */
    if (etat == 0) {
        k = 0;
        longueur = strlen(texte);
    }
    while (commandes_ocsh[k] != NULL) {
        const char *nom = commandes_ocsh[k];
        k++;
        /* La commande commence par ce qui est deja tape : c'est un candidat. */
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
    /* On cherche le dernier caractere non vide avant le mot en cours, pour savoir si on est en
     * debut de commande (debut de ligne, apres ->, ; ou une parenthese). */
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
    /* Debut de commande : on propose les commandes d'ocsh ; sinon on renvoie NULL et readline
     * complete des noms de fichiers. */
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

/* Point d'entree : installe le gestionnaire SIGCHLD, choisit le mode (script ou interactif),
 * lit .ocshrc, puis boucle : prompt, lecture, execution, jusqu'a quit ou Ctrl+D. */
int main(int nb_args, char *args[]){
    /* BLOC 1 : on installe le gestionnaire SIGCHLD (recolte des jobs en arriere-plan). SA_RESTART
     * relance les appels systeme interrompus ; SA_NOCLDSTOP ignore les simples arrets de fils. */
    struct sigaction action_chld;
    action_chld.sa_handler = sur_sigchld;
    sigemptyset(&action_chld.sa_mask);
    action_chld.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &action_chld, NULL);
    /* BLOC 2 : mode script. ./ocsh fichier : on execute le fichier puis on quitte, sans prompt. */
    if (nb_args >= 2) {
        return lancer_script(args[1]);
    }
    /* BLOC 3 : mode normal. Banniere, puis on memorise le dossier de depart (racine) pour
     * raccourcir le prompt. */
    afficher_banniere();
    char racine[1024];
    getcwd(racine, sizeof(racine));
    char dossier[1024];
    getcwd(dossier, sizeof(dossier));
    int n = strlen(racine);
    /* L'entree est-elle un terminal ? Si oui, on active les groupes de processus, les jobs et les
     * couleurs. */
    interactif = isatty(STDIN_FILENO);
#ifdef USE_READLINE
    rl_attempted_completion_function = completer_ocsh;
#endif
    /* Le shell ignore Ctrl+C, Ctrl+Z et les signaux du terminal : seuls les programmes lances les recevront.
     * Chaque fils remet ces signaux a leur comportement par defaut avant execvp. */
    signal(SIGINT,SIG_IGN);
    if (interactif) {
        signal(SIGTSTP, SIG_IGN);
        signal(SIGTTIN, SIG_IGN);
        signal(SIGTTOU, SIG_IGN);
    }

    /* BLOC 4 : fichier de configuration .ocshrc (dossier courant, sinon dossier personnel) : ses
     * lignes sont executees au demarrage. */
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

    /* BLOC 5 : boucle principale. A chaque tour : recolter les jobs, construire le prompt, lire une
     * ligne, l'executer. */
    while (1) {
        /* Affiche les jobs termines depuis le dernier tour. */
        reaper_jobs();
        char prompt[2048];
        getcwd(dossier, sizeof(dossier));
        /* BLOC 5a : couleurs du prompt (vides hors terminal). Le > est vert apres un succes, rouge
         * apres une erreur. */
        const char *cc = interactif ? PC(C_CYAN) : "";
        const char *cb = interactif ? PC(C_BLEU) : "";
        const char *cg = interactif ? (dernier_code == 0 ? PC(C_VERT) : PC(C_ROUGE)) : "";
        const char *cr = interactif ? PC(C_RESET) : "";
        /* BLOC 5b : marqueurs devant le prompt : [Code erreur : n] et la duree si la derniere
         * commande a pris 1 s ou plus. */
        char marque[160] = "";
        if (interactif && a_marqueur && dernier_code != 0 && dernier_code != 128 + SIGTSTP) {
            snprintf(marque, sizeof(marque), "%s[Code erreur : %d]%s ", PC(C_ROUGE), dernier_code, PC(C_RESET));
        }
        if (interactif && a_marqueur && duree_derniere >= 1.0) {
            char duree[64];
            snprintf(duree, sizeof(duree), "%s(%.1fs)%s ", PC(C_GRIS), duree_derniere, PC(C_RESET));
            /* strncat avec la taille restante : on ajoute la duree sans jamais depasser le tampon. */
            strncat(marque, duree, sizeof(marque) - strlen(marque) - 1);
        }
        /* BLOC 5c : forme du prompt. Dans le dossier de depart : ocsh> ; dans un sous-dossier :
         * ocsh/sous/dossier> ; ailleurs : le chemin complet. */
        if (strcmp(dossier, racine) == 0) {
            snprintf(prompt, sizeof(prompt), "%s%socsh%s%s>%s ", marque, cc, cr, cg, cr);
        }
        else if (strncmp(dossier, racine, n) == 0 && dossier[n] == '/') {
            snprintf(prompt, sizeof(prompt), "%s%socsh%s%s%s%s%s>%s ", marque, cc, cr, cb, dossier + n, cr, cg, cr);
        }
        else {
            snprintf(prompt, sizeof(prompt), "%s%socsh%s:%s%s%s%s>%s ", marque, cc, cr, cb, dossier, cr, cg, cr);
        }

        /* BLOC 6 : lecture de la ligne. NULL = Ctrl+D : on sort de la boucle. */
        char *ligne = lire_ligne(prompt);
        if (ligne == NULL) {
            printf("\n");
            break;
        }
        /* Ligne trop longue pour l'historique : refusee. */
        if (strlen(ligne) >= 1024) {
            msg_erreur("ocsh: ligne trop longue\n");
            free(ligne);
            continue;
        }
        /* On range la ligne dans notre historique (commande past), 100 lignes au maximum. */
        if (ligne[0] != '\0' && nb_hist < 100) {
            strcpy(historique[nb_hist], ligne);
            nb_hist++;
        }
        /* debut = premiere lettre non blanche de la ligne. */
        char *debut = ligne;
        while (*debut == ' ' || *debut == '\t') {
            debut++;
        }
        struct timespec t0;
        struct timespec t1;
        /* Chronometre : horloge monotone, qui ne recule pas si l'heure systeme change. */
        clock_gettime(CLOCK_MONOTONIC, &t0);
        /* BLOC 7 : execution. Si la ligne commence par if, while ou for, c'est un bloc de script ;
         * sinon une simple ligne. */
        if (est_ouvrant(debut)) {
            liberer_stmts();
            decouper_ligne_script(ligne);
            /* Le bloc n'est pas termine (fi ou done manquant) : on lit les lignes suivantes avec le
             * prompt >. */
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
                /* Pendant un script, Ctrl+C leve le drapeau interrompu pour pouvoir arreter une boucle while. */
                signal(SIGINT, sur_sigint);
                executer_bloc(stmts, 0, nb_stmts);
                signal(SIGINT, SIG_IGN);
            }
            liberer_stmts();
        }
        else {
            /* Ligne ordinaire : on l'execute. */
            executer_ligne(ligne);
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        /* BLOC 8 : on calcule la duree de la commande (affichee au prompt suivant si elle a pris 1
         * s ou plus). */
        if (*debut != '\0') {
            duree_derniere = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
            a_marqueur = 1;
        }
        /* On libere la ligne (allouee par lire_ligne). */
        free(ligne);
        if (quitter_demande) {
            break;
        }
    }
    return 0;
}