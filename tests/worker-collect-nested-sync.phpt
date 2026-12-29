--TEST--
Test that default Worker::collect() on a last-reference task still syncs nested ThreadSafe objects stored into shared containers
--FILE--
<?php

use pmmp\thread\Runnable;
use pmmp\thread\Thread;
use pmmp\thread\ThreadSafeArray;
use pmmp\thread\Worker;

class PopulateTask extends Runnable{
	public function __construct(private ThreadSafeArray $shared, private int $id){}

	public function run() : void{
		$nested = new ThreadSafeArray();
		$nested["id"] = $this->id;
		$nested["msg"] = "worker_" . $this->id;
		$this->shared[$this->id] = $nested;
	}
}

$shared = new ThreadSafeArray();
$w = new Worker();
$w->start(Thread::INHERIT_ALL);

for($i = 0; $i < 20; $i++){
	//task has no external reference on the creator thread (GC_REFCOUNT == 1 inside worker)
	$w->stack(new PopulateTask($shared, $i));
}

$w->synchronized(function() use ($w) : void{
	while($w->collect() > 0){
		$w->wait();
	}
});
$w->shutdown();

for($i = 0; $i < 20; $i++){
	$nested = $shared[$i];
	if($nested["id"] !== $i || $nested["msg"] !== "worker_$i"){
		echo "MISMATCH at $i\n";
	}
}
echo "OK\n";
?>
--EXPECT--
OK
