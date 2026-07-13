/*
 * 우선순위 역전(Priority Inversion) 재현 데모
 *
 * 환경:
 *   Ubuntu build_essential
 * 
 * 구조:
 *   LOW  스레드 (SCHED_FIFO, prio 10) - mutex 획득 후 "작업" 수행 (오래 걸림)
 *   MID  스레드 (SCHED_FIFO, prio 50) - mutex와 무관, CPU만 계속 점유 (busy loop)
 *   HIGH 스레드 (SCHED_FIFO, prio 90) - mutex 획득해서 짧은 "긴급 작업" 수행
 *
 * 시나리오:
 *   1) LOW가 먼저 시작해서 mutex를 잡음
 *   2) 그 직후 HIGH가 시작되어 mutex를 기다림 (여기서 LOW에게 CPU가 필요, HIGH는 CPU 실행 큐에서 제거됨)
 *   3) 여기서 MID가 끼어들어 CPU를 계속 뺏어감 (MID는 mutex와 무관하므로 정상적으로 스케줄링됨)
 *   4) 결과: HIGH는 LOW가 mutex를 놓을 때까지 기다려야 하는데,
 *      LOW는 MID에게 밀려서 실행을 못 하니 HIGH도 계속 대기 -> "우선순위 역전"
 * 
 * 참고:
 *   1) pthread mutex는 기본적으로 sleeping lock 구조 >> 대기 중엔 CPU를 아예 사용하지 않음.
 *   2) Profinet/EthernetIP/SLMP/Autosar 등 산업/전장 프로토콜에서는 사소한 지연 시간에도 민감하기 때문에
 *      공유 자원을 사용하거나 멀티 프로토콜 환경에선 우선순위 경합 문제를 초기 설계부터 제거하고 시작해야함.
 *
 * 빌드:
 *   gcc -O2 -o demo priority_inversion_demo.c -lpthread  >> 옵티마이즈 옵션이 2인 것은 보통 실시간성 처리에선 0이 아닌 2~3 정도로 타협함.
 *
 * 실행:
 *   sudo ./demo            # PRIO_INHERIT 미적용 (문제 재현)
 *   sudo ./demo --inherit  # PRIO_INHERIT 적용 (문제 해결 확인)
 *   sudo taskset -c 0 ./demo  # 멀티 코어 환경에선 taskset -c 0 옵션 적용해야 재현됨.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <time.h>

static pthread_mutex_t g_mutex;
static volatile int g_use_inherit = 0;

// 시간 측정
static struct timespec g_start_time;

static double get_elapsed_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - g_start_time.tv_sec) * 1000.0 +
           (now.tv_nsec - g_start_time.tv_nsec) / 1e6;
}

static void log_msg(const char *thread_name, const char *msg) {
    printf("[%7.1fms] %-6s %s\n", get_elapsed_ms(), thread_name, msg);
    fflush(stdout);
}

/* SCHED_FIFO 우선순위로 현재 스레드를 설정 */
static void set_thread_priority(int prio) {
    struct sched_param param;
    param.sched_priority = prio;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &param) != 0) {
        fprintf(stderr, "SCHED_FIFO 설정 실패 (root 권한 필요할 수 있음)\n"); // window desktop container 환경에서 잘 안되는 경향이 있음.
    }
}

/* CPU를 실제로 점유하는 busy loop (sleep이 아니라 진짜 연산으로 시간을 씀) */
static void busy_work_ms(double ms) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    volatile long dummy = 0;
    do {
        for (int i = 0; i < 100000; i++)
        {
            dummy += i;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
    } while ((t1.tv_sec - t0.tv_sec) * 1000.0 +
             (t1.tv_nsec - t0.tv_nsec) / 1e6 < ms);
}

/* ---- LOW 우선순위 스레드: mutex를 오래 붙잡음 ---- */
static void *low_priority_thread(void *arg) {
    (void)arg;
    set_thread_priority(10);
    usleep(10 * 1000); /* 살짝 지연 후 시작 (HIGH보다 먼저 mutex 잡도록) */

    log_msg("LOW", "mutex 획득 시도");
    pthread_mutex_lock(&g_mutex);
    log_msg("LOW", "mutex 획득 성공 -> 공유 데이터 작업 시작 (200ms 소요 예정)");

    busy_work_ms(200); // mutex를 쥔 채로 작업

    log_msg("LOW", "작업 완료 -> mutex 반납");
    pthread_mutex_unlock(&g_mutex);
    return NULL;
}

/* ---- MID 우선순위 스레드: mutex와 무관하게 CPU만 계속 점유 ---- */
static void *mid_priority_thread(void *arg) {
    (void)arg;
    set_thread_priority(50);
    usleep(30 * 1000); /* LOW가 mutex를 잡은 후에 끼어들도록 지연 */

    log_msg("MID", "mutex와 무관한 연산 시작 (300ms 동안 CPU 점유)");
    busy_work_ms(300); /* LOW보다 우선순위가 높아서 LOW를 계속 선점함 */
    log_msg("MID", "연산 완료");
    return NULL;
}

/* ---- HIGH 우선순위 스레드: 짧은 긴급 작업, mutex 필요 ---- */
static void *high_priority_thread(void *arg) {
    (void)arg;
    set_thread_priority(90);
    usleep(20 * 1000); // LOW가 mutex를 잡은 직후 시작

    double request_time = get_elapsed_ms();
    log_msg("HIGH", "긴급 작업 -> mutex 필요, 대기 시작");

    pthread_mutex_lock(&g_mutex);
    double acquired_time = get_elapsed_ms();
    log_msg("HIGH", "mutex 획득; 긴급 작업 수행 (5ms 소요)");
    busy_work_ms(5);
    pthread_mutex_unlock(&g_mutex);
    log_msg("HIGH", "긴급 작업 완료 -> mutex 반납");

    double wait_time = acquired_time - request_time;
    printf("\n>>> HIGH 스레드가 mutex를 기다린 시간: %.1fms\n", wait_time);
    if (wait_time > 210.0) {
        printf(">>> 우선순위 역전 (LOW의 200ms 작업보다 오래 대기함)\n");
        printf(">>> MID(중간 우선순위)가 CPU를 점유하는 동안 LOW가 못 돌아서\n");
        printf(">>> mutex를 계속 못 놓고, 결과적으로 HIGH도 계속 블록된 것.\n");
    } else {
        printf(">>> 정상 범위 (LOW의 작업 시간만큼만 대기함).\n");
    }

    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--inherit") == 0) {
        g_use_inherit = 1;
    }

    printf("-------우선순위 역전 데모-------\n");
    printf("모드: %s\n\n", g_use_inherit ? "PRIO_INHERIT 적용" : "PRIO_INHERIT 미적용 (기본 mutex)");

    /* mutex 초기화 */
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    if (g_use_inherit) {
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
    }
    pthread_mutex_init(&g_mutex, &attr);
    pthread_mutexattr_destroy(&attr);

    clock_gettime(CLOCK_MONOTONIC, &g_start_time);

    pthread_t low, mid, high;
    pthread_create(&low, NULL, low_priority_thread, NULL);
    pthread_create(&mid, NULL, mid_priority_thread, NULL);
    pthread_create(&high, NULL, high_priority_thread, NULL);

    pthread_join(low, NULL);
    pthread_join(mid, NULL);
    pthread_join(high, NULL);

    pthread_mutex_destroy(&g_mutex);
    return 0;
}

// multi-core 환경에서는 코어 하나에 할당을 해주어야함
// ex) taskset -c 0 ./priority_inversion_demo.o   // 0번 코어에만 할당하여 multi-core의 영향을 받지 않도록 
