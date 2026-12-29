--TEST--
Test that empty() on ThreadSafe and ThreadSafeArray treats "00", "01", "0abc" as non-empty like PHP
--FILE--
<?php

use pmmp\thread\Thread;
use pmmp\thread\ThreadSafe;
use pmmp\thread\ThreadSafeArray;

class Holder extends ThreadSafe{
	public string $s = "";
}

$cases = ["", "0", "00", "01", "0.0", "0abc", "abc"];

$tsa = new ThreadSafeArray();
$h = new Holder();

foreach($cases as $s){
	//make a non-interned runtime string to test STORE_TYPE_STRING_PTR too
	$dyn = $s === "" ? "" : substr($s . "x", 0, strlen($s));
	$tsa["k"] = $dyn;
	$h->s = $dyn;
	if(empty($tsa["k"]) !== empty($dyn) || empty($h->s) !== empty($dyn)){
		echo "MISMATCH local for " . var_export($dyn, true) . "\n";
	}
}

//also test persisted strings from a dead thread
$persisted = new ThreadSafeArray();
$t = new class($persisted) extends Thread{
	public function __construct(private ThreadSafeArray $arr){}

	public function run() : void{
		foreach(["", "0", "00", "01", "0.0", "0abc"] as $i => $s){
			$this->arr[$i] = $s === "" ? "" : substr($s . "x", 0, strlen($s));
		}
	}
};
$t->start(Thread::INHERIT_NONE);
$t->join();
unset($t);

foreach(["", "0", "00", "01", "0.0", "0abc"] as $i => $s){
	if(empty($persisted[$i]) !== empty($s)){
		echo "MISMATCH persisted for " . var_export($s, true) . "\n";
	}
}
echo "OK\n";
?>
--EXPECT--
OK
