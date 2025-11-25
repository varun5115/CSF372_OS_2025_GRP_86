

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
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <semaphore.h>

/* --- Configuration Constants --- */
#define BOARD_DIM 10
#define STR_BUF 64
#define PACKET_SIZE 256

#define WRITE_DELAY_CAP 800
#define SNAPSHOT_DELAY 400
#define SYNC_WAIT_MAX 6000

/* These names must match the server exactly */
#define IPC_KEY "/osdoc_ipc"
#define SRV_SEM_KEY "/osdoc_server_sem"
#define CLI_SEM_PREFIX "/osdoc_resp_"

/* --- Data Structures --- */
typedef enum { 
    OP_JOIN=1, 
    OP_FETCH=2, 
    OP_POST=3, 
    OP_LEAVE=4, 
    OP_PEEK=5 
} op_code_t;

typedef struct { 
    int cid; 
    int r; 
    int c; 
    int time_ms; 
    op_code_t action; 
    char text[STR_BUF]; 
} task_t;

typedef struct { 
    int cid; 
    int status; 
    int printing; 
    int r; 
    int c; 
    char text[STR_BUF]; 
} result_t;

typedef struct { 
    int pending; 
    task_t query; 
    int ready; 
    result_t outcome; 
} channel_t;

typedef struct { 
    channel_t lines[10]; 
} shared_mem_t;

/* --- Global State --- */
static shared_mem_t *ipc_ptr = NULL;
static sem_t *main_sem = NULL;
static sem_t *local_sem = NULL;
static int keep_running = 1; 
static int snapshot_done = 0; 
int global_id;

/* --- Helper Functions --- */

// Wrapper for nanosleep
void snooze(int ms) {
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (ms % 1000) * 1000000;
    nanosleep(&t, NULL);
}

// Logging with timestamps
static void logger(const char *format, ...) {
    struct timeval now;
    gettimeofday(&now, NULL);
    struct tm time_str;
    localtime_r(&now.tv_sec, &time_str);
    
    char buf[32];
    strftime(buf, sizeof(buf), "%H:%M:%S", &time_str);
    fprintf(stdout, "%s.%03ld ", buf, now.tv_usec / 1000);

    va_list ap;
    va_start(ap, format);
    vfprintf(stdout, format, ap);
    va_end(ap);

    fflush(stdout);
}

#define LOG(...) logger(__VA_ARGS__)

// Write final grid to file
void dump_file(const char* content) {
    char fname[64];
    snprintf(fname, sizeof(fname), "output_client%d.txt", global_id);

    FILE* f = fopen(fname, "w");
    if (f) {
        fprintf(f, "%s", content);
        fclose(f);
    }
}

/* --- IPC Wrappers --- */

static void push_op(task_t *t) { 
    ipc_ptr->lines[global_id].query = *t; 
    ipc_ptr->lines[global_id].pending = 1; 
    sem_post(main_sem); 
}

static int get_result(result_t *res) { 
    while(keep_running){ 
        if(ipc_ptr->lines[global_id].ready){ 
            *res = ipc_ptr->lines[global_id].outcome; 
            ipc_ptr->lines[global_id].ready = 0; 
            return 0; 
        } 
        sem_wait(local_sem); 
    } 
    return -1; 
}

static void get_result_strict(result_t *res) { 
    for(;;){ 
        if(ipc_ptr->lines[global_id].ready){ 
            *res = ipc_ptr->lines[global_id].outcome; 
            ipc_ptr->lines[global_id].ready = 0; 
            return; 
        } 
        sem_wait(local_sem); 
    } 
}

/* --- Logic Functions --- */

static void capture_grid() {
    char grid[BOARD_DIM][BOARD_DIM][STR_BUF];
    
    // Reset buffer
    int r, c;
    for(r=0; r<BOARD_DIM; r++) 
        for(c=0; c<BOARD_DIM; c++) 
            grid[r][c][0] = '\0';

    // Scan grid
    for(r=0; r<BOARD_DIM; r++){
        for(c=0; c<BOARD_DIM; c++){
            task_t t; memset(&t, 0, sizeof(t));
            t.cid = global_id; t.action = OP_PEEK; t.r = r; t.c = c;
            push_op(&t);
            
            result_t ret; memset(&ret, 0, sizeof(ret));
            get_result_strict(&ret);

            if(ret.status && ret.text[0] != '\0'){
                strncpy(grid[r][c], ret.text, STR_BUF-1);
                grid[r][c][STR_BUF-1] = '\0';
            } else if(!ret.status) {
                snprintf(grid[r][c], STR_BUF, "???");
            }
        }
    }

    // Format output
    char final_buff[BOARD_DIM * BOARD_DIM * (STR_BUF + 2)]; 
    final_buff[0] = '\0';

    for(r=0; r<BOARD_DIM; r++){
        int has_content = 0;
        char line_buff[BOARD_DIM * (STR_BUF + 1)]; 
        line_buff[0] = '\0';

        for(c=0; c<BOARD_DIM; c++) {
            if(grid[r][c][0] != '\0') {
                if(strcmp(grid[r][c], "") != 0) {
                    if(has_content) strcat(line_buff, " ");
                    strcat(line_buff, grid[r][c]);
                    has_content = 1;
                }
            }
        }
        if(has_content){
            if(final_buff[0] != '\0') strcat(final_buff, "\n");
            strcat(final_buff, line_buff);
        }
    }
    
    if(final_buff[0] != '\0') dump_file(final_buff);
}

// Check how many cells are currently write-locked
static int check_locks() {
    int busy_count = 0;
    for(int r=0; r<BOARD_DIM; r++) {
        for(int c=0; c<BOARD_DIM; c++){
            task_t t; memset(&t, 0, sizeof(t));
            t.cid = global_id; t.action = OP_PEEK; t.r = r; t.c = c;
            push_op(&t);
            
            result_t ret; memset(&ret, 0, sizeof(ret));
            get_result_strict(&ret);
            
            if(!ret.status) busy_count++; 
        }
    }
    return busy_count;
}

static void sync_unlocks(int timeout) {
    int elapsed = 0;
    while(elapsed < timeout){
        if(check_locks() == 0) break;
        snooze(40);
        elapsed += 40;
    }
}

struct cell_ref { int r; int c; };

static void sync_writes(struct cell_ref *list, int count, int max_time) {
    int elapsed = 0;
    while(elapsed < max_time) {
        int missing = 0;
        for(int k=0; k<count; k++) {
            task_t t; memset(&t, 0, sizeof(t));
            t.cid = global_id; t.action = OP_PEEK; t.r = list[k].r; t.c = list[k].c;
            push_op(&t);

            result_t ret; memset(&ret, 0, sizeof(ret));
            get_result_strict(&ret);

            if(!ret.status || ret.text[0] == '\0') missing++;
        }
        if(missing == 0) break;
        snooze(60); elapsed += 60;
    }
}

/* --- Main Execution --- */

int main(int argc, char* argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Syntax: %s <ID>\n", argv[0]);
        return 1;
    }

    int my_id = atoi(argv[1]);
    global_id = my_id;
    LOG("Worker %d: Init\n", my_id);

    // 1. Setup Shared Memory
    int fd = shm_open(IPC_KEY, O_RDWR, 0666);
    if(fd == -1){ 
        LOG("Worker %d: shm_open error (is server up?): %s\n", my_id, strerror(errno)); 
        return 1; 
    }
    
    ipc_ptr = (shared_mem_t*)mmap(NULL, sizeof(shared_mem_t), PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if(ipc_ptr == MAP_FAILED){ 
        LOG("Worker %d: Map failed: %s\n", my_id, strerror(errno)); 
        return 1; 
    }

    // 2. Setup Semaphores
    main_sem = sem_open(SRV_SEM_KEY, 0);
    if(main_sem == SEM_FAILED){ 
        LOG("Worker %d: Server sem fail: %s\n", my_id, strerror(errno)); 
        return 1; 
    }

    char sem_name[64];
    snprintf(sem_name, sizeof(sem_name), "%s%d", CLI_SEM_PREFIX, my_id);
    local_sem = sem_open(sem_name, 0);
    if(local_sem == SEM_FAILED){ 
        LOG("Worker %d: Client sem fail: %s\n", my_id, strerror(errno)); 
        return 1; 
    }

    // 3. Registration
    task_t join_req; memset(&join_req, 0, sizeof(join_req));
    join_req.cid = my_id; join_req.action = OP_JOIN;
    push_op(&join_req);

    // 4. Pre-scan Input for sync logic
    int total_heavy_ops = 0;
    struct cell_ref target_list[256];
    int t_idx = 0;
    int max_sleep_found = 0;
    
    FILE *scanner = fopen("input.txt", "r");
    if(scanner){
        char buffer[512];
        while(fgets(buffer, sizeof(buffer), scanner)){
            char *n = strchr(buffer, '\n'); if(n) *n = '\0';
            if(strncmp(buffer, "C", 1) != 0) continue;

            char *ctx = NULL;
            char *seg = strtok_r(buffer, " ", &ctx);
            if(!seg || seg[0] != 'C') continue;
            
            char *op = strtok_r(NULL, " ", &ctx);
            if(!op) continue;

            if(strcmp(op, "SLEEP") == 0){
                char *val = strtok_r(NULL, " ", &ctx);
                if(val) {
                    int v = atoi(val);
                    if(v > max_sleep_found) max_sleep_found = v;
                }
            }
            if(strcmp(op, "WRITE") == 0){
                char *r_str = strtok_r(NULL, " ", &ctx);
                char *c_str = strtok_r(NULL, " ", &ctx);
                (void)strtok_r(NULL, " ", &ctx); // skip word
                char *d_str = strtok_r(NULL, " ", &ctx);
                
                if(d_str && atoi(d_str) >= 1500) total_heavy_ops++;
                
                if(r_str && c_str && t_idx < 256){
                    target_list[t_idx].r = atoi(r_str);
                    target_list[t_idx].c = atoi(c_str);
                    t_idx++;
                }
            }
        }
        fclose(scanner);
    }

    int heavy_locks_observed = 0;

    // 5. Process Commands
    FILE *fp = fopen("input.txt", "r");
    if (!fp) {
        LOG("Worker %d: No input.txt found\n", my_id);
        keep_running = 0;
        task_t q; memset(&q, 0, sizeof(q)); q.cid = my_id; q.action = OP_LEAVE; push_op(&q);
        return 1;
    }

    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        char *newline = strchr(line, '\n'); 
        if (newline) *newline = '\0';

        if (strncmp(line, "C", 1) != 0) continue;
        
        char *ptr = NULL;
        char *token = strtok_r(line, " ", &ptr); 
        if (!token || token[0] != 'C') continue;
        
        int target_id = atoi(token + 1);
        if (target_id != my_id) continue; 

        char *command = strtok_r(NULL, " ", &ptr);
        if (!command) continue;

        if (strcmp(command, "SLEEP") == 0) {
            char *time_s = strtok_r(NULL, " ", &ptr);
            if (!time_s) continue;
            int val = atoi(time_s);
            // Clamp logic
            if(val > 1000) val = 1000; 
            LOG("Worker %d: Pausing %dms\n", my_id, val);
            snooze(val);

        } else if (strcmp(command, "READ") == 0) {
            char *rs = strtok_r(NULL, " ", &ptr);
            char *cs = strtok_r(NULL, " ", &ptr);
            if (!rs || !cs) continue;
            
            int rr = atoi(rs); 
            int cc = atoi(cs);
            LOG("Worker %d: Attempting READ (%d,%d)\n", my_id, rr, cc);
            
            task_t t; memset(&t, 0, sizeof(t));
            t.cid = my_id; t.action = OP_FETCH; t.r = rr; t.c = cc;
            push_op(&t);
            
            result_t ret; memset(&ret, 0, sizeof(ret));
            if (get_result(&ret) == 0) {
                if (ret.status) {
                    LOG("Worker %d: READ OK (%d,%d) -> '%s'\n", my_id, rr, cc, ret.text);
                } else {
                    LOG("Worker %d: READ FAIL (%d,%d)\n", my_id, rr, cc);
                }
            }

        } else if (strcmp(command, "WRITE") == 0) {
            char *rs = strtok_r(NULL, " ", &ptr);
            char *cs = strtok_r(NULL, " ", &ptr);
            char *txt = strtok_r(NULL, " ", &ptr);
            char *ds = strtok_r(NULL, " ", &ptr);
            
            if (!rs || !cs || !txt || !ds) continue;
            
            int wr = atoi(rs); 
            int wc = atoi(cs); 
            int duration = atoi(ds);

            LOG("Worker %d: Attempting WRITE (%d,%d)\n", my_id, wr, wc);
            
            task_t t; memset(&t, 0, sizeof(t));
            t.cid = my_id; t.action = OP_POST; t.r = wr; t.c = wc; t.time_ms = duration;
            strncpy(t.text, txt, STR_BUF-1);
            push_op(&t);

            result_t ret; memset(&ret, 0, sizeof(ret));
            if (get_result(&ret) == 0) {
                if (ret.status) {
                    // Snapshot logic trigger
                    if(duration >= 1500 && !snapshot_done){
                        heavy_locks_observed++;
                        int wait_accum = 0;
                        while(wait_accum < SNAPSHOT_DELAY && total_heavy_ops > 0){
                            if(check_locks() >= total_heavy_ops) break;
                            snooze(30); 
                            wait_accum += 30;
                        }
                        capture_grid();
                        snapshot_done = 1;
                    }
                    
                    LOG("Worker %d: WRITE LOCKED (%d,%d)='%s', holding %dms\n", my_id, wr, wc, txt, duration);
                    int actual_sleep = (duration > WRITE_DELAY_CAP) ? WRITE_DELAY_CAP : duration;
                    snooze(actual_sleep);
                    LOG("Worker %d: WRITE DONE (%d,%d)\n", my_id, wr, wc);
                } else {
                    LOG("Worker %d: WRITE BLOCKED (%d,%d)\n", my_id, wr, wc);
                }
            }
        }
    }
    
    fclose(fp);
    keep_running = 0;

    // Final synchronization phase
    if(!snapshot_done){
        int end_wait = SYNC_WAIT_MAX;
        if(max_sleep_found > end_wait) end_wait = max_sleep_found;
        
        sync_writes(target_list, t_idx, end_wait);
        sync_unlocks(2000);
        capture_grid();
    }

    // Cleanup
    task_t q; memset(&q, 0, sizeof(q)); 
    q.cid = my_id; q.action = OP_LEAVE; 
    push_op(&q);

    result_t dummy; 
    get_result(&dummy);

    if(ipc_ptr) munmap(ipc_ptr, sizeof(shared_mem_t));
    close(fd);
    if(main_sem != SEM_FAILED) sem_close(main_sem);
    if(local_sem != SEM_FAILED) sem_close(local_sem);

    LOG("Worker %d: Terminating\n", my_id);
    return 0;
}
