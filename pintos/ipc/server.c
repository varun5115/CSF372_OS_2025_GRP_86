
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <stdarg.h>
#include <sys/time.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <semaphore.h>

/* --- Configuration --- */
#define DIM 10
#define TXT_LEN 64
#define MAX_WORKERS 10

/* IPC Identifiers - Must match client exactly */
#define KEY_SHM "/osdoc_ipc"
#define KEY_SEM_MAIN "/osdoc_server_sem"
#define KEY_SEM_CLI_PFX "/osdoc_resp_"

/* --- Operations --- */
typedef enum { 
    REQ_JOIN=1, 
    REQ_GET=2, 
    REQ_PUT=3, 
    REQ_QUIT=4, 
    REQ_PEEK=5 
} req_type_t;

/* --- Data Structures --- */
typedef struct { 
    int uid; 
    int r; 
    int c; 
    int duration; 
    req_type_t op; 
    char content[TXT_LEN]; 
} job_t;

typedef struct { 
    int uid; 
    int ok; 
    int is_peek; 
    int r; 
    int c; 
    char content[TXT_LEN]; 
} reply_t;

typedef struct { 
    int busy; 
    job_t input; 
    int done; 
    reply_t output; 
} mailbox_t;

typedef struct { 
    mailbox_t boxes[MAX_WORKERS]; 
} shared_data_t;

typedef struct { 
    int owner; 
    int active; 
    char val[TXT_LEN]; 
} grid_cell_t;

/* --- Global State --- */
static grid_cell_t grid[DIM][DIM];
static int worker_status[MAX_WORKERS]; 
static int total_joined = 0;      
static int total_left = 0;              

static shared_data_t *shared_mem = NULL;
static sem_t *main_sem = NULL;
static sem_t *worker_sems[MAX_WORKERS];

/* --- Helper Functions --- */

static void log_msg(const char *fmt, ...) {
    struct timeval now; 
    gettimeofday(&now, NULL); 
    struct tm tstruc; 
    localtime_r(&now.tv_sec, &tstruc); 
    char buf[32]; 
    strftime(buf, sizeof(buf), "%H:%M:%S", &tstruc); 
    fprintf(stdout, "%s.%03ld ", buf, now.tv_usec/1000); 
    
    va_list args; 
    va_start(args, fmt); 
    vfprintf(stdout, fmt, args); 
    va_end(args); 
    fflush(stdout);
}

#define LOG(...) log_msg(__VA_ARGS__)

static void reset_grid(){ 
    for(int r=0; r<DIM; r++) 
        for(int c=0; c<DIM; c++){ 
            grid[r][c].owner = -1; 
            grid[r][c].active = 0; 
            grid[r][c].val[0] = '\0'; 
        } 
    memset(worker_status, 0, sizeof(worker_status)); 
}

static void save_final_state(){ 
    FILE *f = fopen("output.txt", "w"); 
    if(!f) return; 
    
    for(int r=0; r<DIM; r++){ 
        char buffer[DIM*(TXT_LEN+1)]; 
        buffer[0] = '\0'; 
        int found = 0; 
        
        for(int c=0; c<DIM; c++){ 
            if(grid[r][c].val[0] != '\0'){ 
                if(found) strcat(buffer, " "); 
                strcat(buffer, grid[r][c].val); 
                found = 1; 
            } 
        } 
        if(found) fprintf(f, "%s\n", buffer); 
    } 
    fclose(f); 
}

/* --- Timer Thread for Unlocking --- */
struct timer_data { int r; int c; int uid; int time; };

static void *timer_task(void *arg){
    struct timer_data *d = (struct timer_data*)arg;
    struct timespec ts; 
    ts.tv_sec = d->time / 1000; 
    ts.tv_nsec = (d->time % 1000) * 1000000;
    
    nanosleep(&ts, NULL);
    
    grid[d->r][d->c].active = 0;
    grid[d->r][d->c].owner = -1;
    LOG("Core: User %d RELEASE (%d,%d)\n", d->uid, d->r, d->c);
    
    free(d);
    return NULL;
}

/* --- Request Handler --- */
static void handle_job(job_t *j){
    int id = j->uid;
    
    if(j->op == REQ_JOIN){
        if(worker_status[id] == 0){ 
            worker_status[id] = 1; 
            total_joined++; 
        }
        return;
    }
    
    if(j->op == REQ_QUIT){
        if(worker_status[id] == 1){ 
            worker_status[id] = 0; 
            total_left++; 
        }
        reply_t r; memset(&r, 0, sizeof(r)); 
        r.uid = id; r.ok = 1; 
        shared_mem->boxes[id].output = r; 
        shared_mem->boxes[id].done = 1; 
        sem_post(worker_sems[id]);
        return;
    }
    
    if(j->op == REQ_GET || j->op == REQ_PEEK){ 
        int r = j->r, c = j->c; 
        reply_t rep; memset(&rep, 0, sizeof(rep)); 
        rep.uid = id; 
        rep.is_peek = (j->op == REQ_PEEK); 
        rep.r = r; rep.c = c; 
        
        if(r < 0 || r >= DIM || c < 0 || c >= DIM){ 
            rep.ok = 0; 
        } else { 
            if(grid[r][c].active){ 
                rep.ok = 0; 
                if(!rep.is_peek) LOG("Core: User %d READ-LOCK FAIL (%d,%d)\n", id, r, c); 
                else LOG("Core: User %d SNAPSHOT FAIL (%d,%d)\n", id, r, c); 
            } else { 
                rep.ok = 1; 
                strncpy(rep.content, grid[r][c].val, TXT_LEN-1); 
                if(!rep.is_peek) LOG("Core: User %d READ OK (%d,%d)\n", id, r, c); 
            } 
        }
        shared_mem->boxes[id].output = rep; 
        shared_mem->boxes[id].done = 1; 
        sem_post(worker_sems[id]); 
        return; 
    }
    
    if(j->op == REQ_PUT){ 
        int r = j->r, c = j->c; 
        reply_t rep; memset(&rep, 0, sizeof(rep)); 
        rep.uid = id; rep.r = r; rep.c = c; 
        
        if(r < 0 || r >= DIM || c < 0 || c >= DIM){ 
            rep.ok = 0; 
        } else { 
            if(grid[r][c].active){ 
                rep.ok = 0; 
                LOG("Core: User %d WRITE-LOCK FAIL (%d,%d)\n", id, r, c); 
            } else { 
                grid[r][c].active = 1; 
                grid[r][c].owner = id; 
                strncpy(grid[r][c].val, j->content, TXT_LEN-1); 
                grid[r][c].val[TXT_LEN-1] = '\0'; 
                
                rep.ok = 1; 
                LOG("Core: User %d WRITE OK (%d,%d)\n", id, r, c); 
                
                int d = j->duration; 
                if(d < 0) d = 0; 
                
                pthread_t th; 
                struct timer_data *td = malloc(sizeof(*td)); 
                td->r = r; td->c = c; td->uid = id; td->time = d; 
                pthread_create(&th, NULL, timer_task, td); 
                pthread_detach(th); 
            } 
        }
        shared_mem->boxes[id].output = rep; 
        shared_mem->boxes[id].done = 1; 
        sem_post(worker_sems[id]); 
        return; 
    }
}

/* --- Main Execution --- */

int main(){ 
    LOG("Core: Booting...\n"); 
    
    int shm_fd = shm_open(KEY_SHM, O_CREAT|O_RDWR, 0666); 
    if(shm_fd == -1){ LOG("Core: SHM error: %s\n", strerror(errno)); return 1; } 
    
    if(ftruncate(shm_fd, sizeof(shared_data_t)) == -1){ LOG("Core: Truncate error: %s\n", strerror(errno)); return 1; } 
    
    shared_mem = (shared_data_t*)mmap(NULL, sizeof(shared_data_t), PROT_READ|PROT_WRITE, MAP_SHARED, shm_fd, 0); 
    if(shared_mem == MAP_FAILED){ LOG("Core: Map error: %s\n", strerror(errno)); return 1; } 
    
    memset(shared_mem, 0, sizeof(*shared_mem)); 
    
    main_sem = sem_open(KEY_SEM_MAIN, O_CREAT, 0666, 0); 
    if(main_sem == SEM_FAILED){ LOG("Core: Main sem error: %s\n", strerror(errno)); return 1; }
    
    for(int i=0; i<MAX_WORKERS; i++){ 
        char sname[64]; 
        snprintf(sname, sizeof(sname), "%s%d", KEY_SEM_CLI_PFX, i); 
        worker_sems[i] = sem_open(sname, O_CREAT, 0666, 0); 
        if(worker_sems[i] == SEM_FAILED){ LOG("Core: Worker sem %d error: %s\n", i, strerror(errno)); return 1; } 
    }
    
    reset_grid();
    
    int running = 1;
    while(running){ 
        if(sem_wait(main_sem) == -1){
            if(errno == EINTR) continue;
            LOG("Core: Sem wait error: %s\n", strerror(errno));
            break;
        }
        
        for(int i=0; i<MAX_WORKERS; i++){
            if(shared_mem->boxes[i].busy){
                job_t j = shared_mem->boxes[i].input;
                shared_mem->boxes[i].busy = 0;
                handle_job(&j);
            }
        }
        
        if(total_joined > 0 && total_left == total_joined){
            int remaining = 0; 
            for(int i=0; i<MAX_WORKERS; i++) 
                if(shared_mem->boxes[i].busy){ remaining = 1; break; }
            
            if(!remaining) running = 0;
        }
    }
    
    if(total_joined > 0 && total_left == total_joined){ save_final_state(); }
    
    // Clean shutdown
    munmap(shared_mem, sizeof(*shared_mem)); 
    close(shm_fd); 
    shm_unlink(KEY_SHM);
    
    sem_close(main_sem); 
    sem_unlink(KEY_SEM_MAIN);
    
    for(int i=0; i<MAX_WORKERS; i++){ 
        if(worker_sems[i] != SEM_FAILED){ 
            sem_close(worker_sems[i]); 
            char sname[64]; 
            snprintf(sname, sizeof(sname), "%s%d", KEY_SEM_CLI_PFX, i); 
            sem_unlink(sname);
        } 
    }
    
    LOG("Core: Halted\n"); 
    return 0; 
}
